#include "transcript.hpp"
#include "../fx/effects.hpp"
#include "../fx/tween.hpp"
#include "../irc/protocol.hpp"
#include "../model.hpp"
#include "../render/graphics.hpp"
#include "../theme/theme.hpp"
#include "buffer_chrome.hpp"
#include "channel_avatar.hpp"
#include "chat_games.hpp"
#include "foundry_avatar.hpp"
#include "fuse_jump.hpp"
#include "irc_format.hpp"
#include "logic.hpp"
#include "media_preview.hpp"
#include "message_selection.hpp"
#include "presentation.hpp"
#include "ui.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <core/files/resource_paths.h>
#include <core/input/key_modifiers.h>
#include <core/text_clipboard.h>
#include <core/timer_manager.h>
#include <cstdio>
#include <ctime>
#include <limits>
#include <numbers>
#include <optional>
#include <render/animation/animation_manager.h>
#include <render/animation/motion_service.h>
#include <render/core/image_decoder.h>
#include <render/core/renderer.h>
#include <render/scene/input_area.h>
#include <render/scene/input_dispatcher.h>
#include <render/scene/rect_node.h>
#include <render/scene/text_node.h>
#include <span>
#include <spawn.h>
#include <sys/wait.h>
#include <ui/controls/box.h>
#include <ui/controls/button.h>
#include <ui/controls/glyph.h>
#include <ui/controls/image.h>
#include <ui/controls/label.h>
#include <ui/controls/scroll_view.h>
#include <ui/controls/scrollbar.h>
#include <ui/controls/select_popup_context.h>
#include <ui/controls/spinner.h>
#include <ui/style.h>
#include <unordered_map>
#include <utility>
#include <wayland-client-protocol.h>
#include <xkbcommon/xkbcommon-keysyms.h>

extern char **environ;

namespace blast {
namespace {
constexpr size_t absent = std::numeric_limits<size_t>::max();
// Wayland cursor-shape-v1 values, matching the SDK's uint32_t cursor API.
constexpr uint32_t cursorArrow = 1, cursorPointer = 4, cursorText = 9;
// Shared across pane destruction so an outstanding desktop launcher is still reaped.
std::vector<pid_t> urlOpeners;
// UI-only entry identities must not collide between retained transcript views.
uint64_t nextFocusMessageIdentity = 1;
constexpr std::array<std::string_view, 6> quickReactions = {"👍", "❤️", "😂", "🎉", "👀", "✅"};

bool capability(const Model &model, const Buffer &buffer, std::string_view name) {
    const auto network = model.networks.find(buffer.server);
    if (network == model.networks.end())
        return false;
    for (const auto &entry : network->second.caps)
        if (entry == name ||
            (entry.starts_with(name) && entry.size() > name.size() && entry[name.size()] == '='))
            return true;
    return false;
}
bool replyAllowed(const Model &model, const Buffer &buffer) {
    const auto network = model.networks.find(buffer.server);
    return network != model.networks.end() && network->second.state == "Ready" &&
           capability(model, buffer, "message-tags") &&
           irc::clientTagAllowed(network->second.clientTagDeny, "+reply");
}
bool historyReady(const Model &model, const Buffer &buffer) {
    const auto network = model.networks.find(buffer.server);
    if (network == model.networks.end() || network->second.state != "Ready" ||
        (buffer.kind != "query" && (buffer.kind != "channel" || !buffer.joined)))
        return false;
    if (capability(model, buffer, "chathistory") || capability(model, buffer, "draft/chathistory"))
        return true;
    return capability(model, buffer, "znc.in/playback") &&
           std::any_of(model.servers.begin(), model.servers.end(), [&](const auto &server) {
               return server.name == buffer.server && server.bouncer == "znc";
           });
}
bool ownReaction(const Network &network, const Message &message, std::string_view emoji) {
    const auto reaction = std::find_if(message.reactions.begin(), message.reactions.end(),
                                       [&](const auto &entry) { return entry.first == emoji; });
    if (reaction == message.reactions.end() || network.nick.empty())
        return false;
    const auto nick = irc::casefold(network.nick, network.caseMapping);
    return std::any_of(reaction->second.begin(), reaction->second.end(), [&](const auto &owner) {
        return irc::casefold(owner, network.caseMapping) == nick;
    });
}
bool reactionAllowed(const Model &model, const Buffer &buffer, const Message &message,
                     std::string_view emoji) {
    const auto network = model.networks.find(buffer.server);
    return network != model.networks.end() && network->second.state == "Ready" &&
           replyAllowed(model, buffer) &&
           irc::clientTagAllowed(network->second.clientTagDeny,
                                 ownReaction(network->second, message, emoji) ? "+draft/unreact"
                                                                              : "+draft/react");
}
bool quotable(const Buffer &buffer, const Message &message) {
    return buffer.kind != "search" && buffer.kind != "mentions" && !message.deleted &&
           !message.presence && !message.id.empty();
}
bool referenceable(const Buffer &buffer, const Message &message) {
    return quotable(buffer, message) && !message.pending && !message.id.starts_with("local:");
}
bool reactionPickerAllowed(const Model &model, const Buffer &buffer, const Message &message) {
    if (!referenceable(buffer, message) || !replyAllowed(model, buffer))
        return false;
    const auto &network = model.networks.at(buffer.server);
    if (network.state != "Ready")
        return false;
    if (irc::clientTagAllowed(network.clientTagDeny, "+draft/react"))
        return true;
    if (!irc::clientTagAllowed(network.clientTagDeny, "+draft/unreact"))
        return false;
    return std::any_of(
        message.reactions.begin(), message.reactions.end(),
        [&](const auto &reaction) { return ownReaction(network, message, reaction.first); });
}
bool typedActivity(const Message &message) {
    return message.presence && !message.action && message.activity != ActivityKind::None;
}
constexpr bool allowedUrl(std::string_view url) {
    for (const unsigned char c : url)
        if (c <= 32 || c == 127)
            return false;
    const auto colon = url.find(':');
    if (colon == std::string_view::npos)
        return false;
    const auto scheme = url.substr(0, colon);
    auto is = [&](std::string_view candidate) {
        if (scheme.size() != candidate.size())
            return false;
        for (size_t i = 0; i < scheme.size(); ++i) {
            char c = scheme[i];
            if (c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
            if (c != candidate[i])
                return false;
        }
        return true;
    };
    return colon + 1 < url.size() &&
           (is("http") || is("https") || is("irc") || is("ircs") || is("mailto"));
}
static_assert(allowedUrl("https://example.org/a?b=c") && allowedUrl("HTTPS://example.org") &&
              !allowedUrl("javascript:alert(1)") && !allowedUrl("file:///etc/passwd") &&
              !allowedUrl("https://example.org\n--help") && !allowedUrl("--help"));

std::string localDate(int64_t timestamp, const char *format) {
    if (!timestamp)
        return {};
    const std::time_t value = timestamp;
    std::tm local{};
    char text[128];
    if (!localtime_r(&value, &local) || !std::strftime(text, sizeof(text), format, &local))
        return {};
    return text;
}
constexpr std::string_view activityClockPrefix = "· ";
int64_t displayDay(int64_t timestamp) {
    const std::time_t value = timestamp;
    std::tm local{};
    return timestamp && localtime_r(&value, &local) ? int64_t(local.tm_year) * 512 + local.tm_yday
                                                   : std::numeric_limits<int64_t>::min();
}
int clockPair(std::string_view time, size_t offset, int maximum) {
    if (time.size() < offset + 2 || time[offset] < '0' || time[offset] > '9' ||
        time[offset + 1] < '0' || time[offset + 1] > '9')
        return -1;
    const int value = (time[offset] - '0') * 10 + time[offset + 1] - '0';
    return value <= maximum ? value : -1;
}
std::string clockText(const Message &message, bool twelveHour, bool seconds) {
    const std::time_t value = message.timestamp;
    std::tm local{};
    int hour = -1, minute = -1, second = -1;
    if (message.timestamp && localtime_r(&value, &local)) {
        hour = local.tm_hour;
        minute = local.tm_min;
        second = local.tm_sec;
    } else if (message.time.size() >= 16 && message.time[10] == 'T' && message.time[13] == ':') {
        hour = clockPair(message.time, 11, 23);
        minute = clockPair(message.time, 14, 59);
        if (seconds && message.time.size() >= 19 && message.time[16] == ':')
            second = clockPair(message.time, 17, 60);
    }
    if (hour < 0 || minute < 0)
        return seconds ? "--:--:--" : "--:--";
    const int displayedHour = twelveHour ? (hour + 11) % 12 + 1 : hour;
    char text[16];
    std::snprintf(text, sizeof(text), "%02d:%02d", displayedHour, minute);
    std::string result(text);
    if (seconds) {
        if (second < 0)
            result += ":--";
        else {
            std::snprintf(text, sizeof(text), ":%02d", second);
            result += text;
        }
    }
    if (twelveHour)
        result += hour < 12 ? " AM" : " PM";
    return result;
}
int64_t displayMinute(const Message &message) {
    if (message.timestamp) {
        const std::time_t seconds = message.timestamp;
        std::tm local{};
        if (!localtime_r(&seconds, &local))
            return -1;
        return (int64_t(local.tm_year) + 1900) * 100000000 + (local.tm_mon + 1) * 1000000 +
               local.tm_mday * 10000 + local.tm_hour * 100 + local.tm_min;
    }
    const std::string_view time = message.time;
    if (time.size() < 16 || time[4] != '-' || time[7] != '-' || time[10] != 'T' ||
        time[13] != ':' || time.substr(11, 2) > "23" || time.substr(14, 2) > "59")
        return -1;
    int64_t result = 0;
    for (const std::size_t i : {0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15}) {
        if (time[i] < '0' || time[i] > '9')
            return -1;
        result = result * 10 + (time[i] - '0');
    }
    return result;
}
bool sameDisplayMinute(const Message &left, const Message &right) {
    if (left.timestamp && left.timestamp == right.timestamp)
        return true;
    const auto value = displayMinute(left);
    return value >= 0 && value == displayMinute(right);
}
bool outboxFailure(const Message &message) {
    return message.own && message.label.starts_with(outboxLabelPrefix) &&
           (message.sendStatus == SendStatus::Failed || message.sendStatus == SendStatus::Unknown);
}
bool outboxIndicator(const Message &message) {
    return message.own && message.label.starts_with(outboxLabelPrefix) &&
           (outboxFailure(message) || message.sendStatus == SendStatus::Waiting ||
            message.sendStatus == SendStatus::Queued);
}
const char *sendIndicator(const Message &message) {
    if (!message.own || message.presence || message.deleted)
        return nullptr;
    switch (message.sendStatus) {
    case SendStatus::Waiting:
        return "Waiting to send";
    case SendStatus::Failed:
        return "Not sent";
    case SendStatus::Unknown:
        return outboxFailure(message) ? "Delivery unconfirmed" : nullptr;
    case SendStatus::Queued:
        return "Queued locally";
    case SendStatus::Sent:
        return "Written to connection";
    case SendStatus::Confirmed:
        return "Confirmed by IRC server";
    default:
        return nullptr;
    }
}
const char *sendDescription(const Model &model, const Buffer &b, const Message &message) {
    if (message.sendStatus != SendStatus::Waiting)
        return sendIndicator(message);
    const auto n = model.networks.find(b.server);
    if (n == model.networks.end() || n->second.state != "Ready")
        return "Waiting for connection";
    return b.kind == "channel" && !b.joined ? "Waiting to join channel" : "Queued locally";
}
unsigned char nickByte(unsigned char c, std::string_view mapping) {
    if (c >= 'A' && c <= 'Z')
        return c + ('a' - 'A');
    if (mapping != "ascii") {
        if (c == '[')
            return '{';
        if (c == ']')
            return '}';
        if (c == '\\')
            return '|';
        if (mapping != "strict-rfc1459" && c == '^')
            return '~';
    }
    return c;
}
bool sameNick(std::string_view left, std::string_view right, std::string_view mapping) {
    return left.size() == right.size() &&
           std::equal(left.begin(), left.end(), right.begin(),
                      [&](unsigned char a, unsigned char b) {
                          return nickByte(a, mapping) == nickByte(b, mapping);
                      });
}
uint32_t nickHash(std::string_view nick, std::string_view mapping = "ascii") {
    uint32_t hash = 2166136261u;
    for (unsigned char c : nick)
        hash = (hash ^ nickByte(c, mapping)) * 16777619u;
    return hash;
}
Color resolveNickColor(const Model &model, const std::string &nick, const std::string &server,
                       const Color *background) {
    const auto network = model.networks.find(server);
    const std::string_view mapping = network == model.networks.end()
                                         ? std::string_view("rfc1459")
                                         : std::string_view(network->second.caseMapping);
    if (!model.settings.nickColors.empty()) {
        Color color;
        for (const auto &[name, value] : model.settings.nickColors)
            if (sameNick(name, nick, mapping) && tryParseHexColor(value, color))
                return color;
    }
    const auto hash = nickHash(nick, mapping);
    const auto color = model.settings.nickPalette == "THEME"
                           ? withAlpha(themeNickColor(hash), 1.f)
                           : hsv(model.settings.nickPalette == "CLASSIC" ? (hash % 12) / 12.f
                                                                         : (hash % 360) / 360.f,
                                 model.settings.nickPalette == "VIVID" ? .85f : .6f,
                                 model.settings.nickPalette == "CLASSIC" ? .85f : .92f);
    if (!background)
        return color;
    const float luminance = relativeLuminance(*background);
    const auto contrast = [luminance](Color candidate) {
        const float foreground = relativeLuminance(candidate);
        return (std::max(luminance, foreground) + .05f) / (std::min(luminance, foreground) + .05f);
    };
    if (contrast(color) >= 4.5f)
        return color;
    const auto endpoint = readableTextColorForBackground(*background);
    float low = 0, high = 1;
    Color passing = endpoint;
    for (int i = 0; i < 24; ++i) {
        const float middle = (low + high) * .5f;
        const auto candidate = lerpColor(color, endpoint, middle);
        const auto quantize = [](float channel) { return std::round(channel * 255.f) / 255.f; };
        const auto encoded =
            rgba(quantize(candidate.r), quantize(candidate.g), quantize(candidate.b));
        if (contrast(candidate) >= 4.5f && contrast(encoded) >= 4.5f) {
            high = middle;
            passing = candidate;
        } else
            low = middle;
    }
    return passing;
}
} // namespace
Color nickColor(const Model &model, const std::string &nick, const std::string &server) {
    return resolveNickColor(model, nick, server, nullptr);
}
Color nickTextColor(const Model &model, const std::string &nick, const std::string &server,
                    Color background) {
    return resolveNickColor(model, nick, server, &background);
}
namespace {
size_t signature(const Message &message, const Message *previous) {
    size_t hash = 0;
    auto mix = [&](size_t value) { hash ^= value + 0x9e3779b9 + (hash << 6) + (hash >> 2); };
    for (const auto *text : {&message.text, &message.nick, &message.reply, &message.id,
                             &message.time, &message.mentionNick})
        mix(std::hash<std::string>{}(*text));
    mix(std::hash<int64_t>{}(message.timestamp));
    mix(unsigned(message.deleted) | unsigned(message.presence) << 1 |
        unsigned(message.action) << 2 | unsigned(message.pending) << 3 |
        unsigned(message.own) << 4 | unsigned(message.mention) << 5);
    mix(static_cast<size_t>(message.activity));
    mix(sendIndicator(message) != nullptr);
    mix(outboxIndicator(message));
    mix(outboxFailure(message));
    for (const auto &[emoji, nicks] : message.reactions) {
        mix(std::hash<std::string>{}(emoji));
        for (const auto &nick : nicks)
            mix(std::hash<std::string>{}(nick));
    }
    if (previous) {
        mix(std::hash<std::string>{}(previous->nick));
        mix(std::hash<int64_t>{}(previous->timestamp));
        mix(std::hash<std::string>{}(previous->time));
        mix(unsigned(previous->action) | unsigned(previous->presence) << 1);
    }
    return hash;
}
struct RichLink {
    size_t start, end;
    std::string url;
};
std::vector<RichLink> detectLinks(const IrcDocument &document) {
    std::vector<RichLink> links;
    for (size_t startByte = 0; startByte < document.text.size();) {
        while (startByte < document.text.size() &&
               std::isspace(static_cast<unsigned char>(document.text[startByte])))
            ++startByte;
        size_t end = startByte;
        while (end < document.text.size() &&
               !std::isspace(static_cast<unsigned char>(document.text[end])))
            ++end;
        size_t first = startByte;
        while (first < end && (document.text[first] == '(' || document.text[first] == '[' ||
                               document.text[first] == '<' || document.text[first] == '"'))
            ++first;
        size_t last = end;
        while (last > first &&
               std::string_view(".,;!?>\"").find(document.text[last - 1]) != std::string_view::npos)
            --last;
        for (const auto &pair : {std::pair('(', ')'), std::pair('[', ']')}) {
            while (last > first && document.text[last - 1] == pair.second &&
                   std::count(document.text.begin() + first, document.text.begin() + last,
                              pair.second) > std::count(document.text.begin() + first,
                                                        document.text.begin() + last, pair.first))
                --last;
        }
        const auto url = std::string_view(document.text).substr(first, last - first);
        if (allowedUrl(url))
            links.push_back({first, last, std::string(url)});
        startByte = end;
    }
    return links;
}
std::string markup(std::string_view text, const IrcStyle &style, bool link, bool colors = true) {
    auto painted = style;
    painted.foreground.reset();
    painted.underline |= link;
    return ircMarkup(text, painted, colors);
}
struct Fragment {
    std::string text, url;
    TextFont font;
    std::array<std::optional<Color>, 2> color;
    float x = 0, y = 0, width = 0, height = 0, baseline = 0;
    size_t linkStart = absent, displayBegin = 0, displayEnd = 0;
    MessageSelectionFragment selection;
    bool selectionReady = false;
    std::string nick;
    float inset = 0;
    std::string selectionMarkup;
};
struct VisualLine {
    float top = 0, height = 0;
    size_t firstFragment = 0, endFragment = 0, displayBegin = 0, displayEnd = 0;
};
struct RichLayout {
    std::vector<Fragment> fragments;
    std::vector<VisualLine> lines;
    float width = 0, height = 0;
};
std::vector<NickAnnotation> annotateNicksWithLinks(const Model &model, const Buffer &buffer,
                                                   const IrcDocument &document,
                                                   std::string_view author,
                                                   const std::vector<RichLink> &links,
                                                   std::string_view matchedNick = {}) {
    std::vector<NickAnnotation> mentions;
    const auto network = model.networks.find(buffer.server);
    const auto mapping = network == model.networks.end() ? "rfc1459" : network->second.caseMapping;
    auto nickCharacter = [](gunichar c) {
        return g_unichar_isalnum(c) || g_unichar_ismark(c) ||
               (c < 128 && std::string_view("-_[]\\`^{}|").find(char(c)) != std::string_view::npos);
    };
    for (size_t at = 0; at < document.text.size();) {
        const auto *start = document.text.c_str() + at;
        if (!nickCharacter(g_utf8_get_char(start))) {
            at = g_utf8_next_char(start) - document.text.c_str();
            continue;
        }
        size_t end = at;
        while (end < document.text.size() &&
               nickCharacter(g_utf8_get_char(document.text.c_str() + end)))
            end = g_utf8_next_char(document.text.c_str() + end) - document.text.c_str();
        const bool url = std::any_of(links.begin(), links.end(), [&](const auto &link) {
            return at < link.end && end > link.start;
        });
        if (!url) {
            const auto word = std::string_view(document.text).substr(at, end - at);
            for (const auto &nick : buffer.nicks)
                if (sameNick(nick.name, word, mapping)) {
                    mentions.push_back({at, end, nick.name});
                    break;
                }
            if (mentions.empty() || mentions.back().begin != at) {
                if (!matchedNick.empty() && sameNick(matchedNick, word, mapping))
                    mentions.push_back({at, end, std::string(matchedNick)});
                else if (sameNick(author, word, mapping))
                    mentions.push_back({at, end, std::string(author)});
                else if (network != model.networks.end() &&
                         sameNick(network->second.nick, word, mapping))
                    mentions.push_back({at, end, network->second.nick});
                else if (buffer.kind == "query" && sameNick(buffer.target, word, mapping))
                    mentions.push_back({at, end, buffer.target});
            }
        }
        at = end;
    }
    return mentions;
}

RichLayout wrap(Renderer &renderer, const IrcDocument &document, float size, float width,
                const TextFont &baseFont, float minimumLine, int columns, const Model &model,
                const Buffer &buffer, const std::string &author, std::string_view matchedNick,
                bool emphasizeMention, const std::array<Color, 2> &backgrounds, Color normal) {
    if (matchedNick.empty())
        emphasizeMention = false;
    RichLayout result;
    const auto links = detectLinks(document);
    std::vector<size_t> boundaries;
    const auto characters = g_utf8_strlen(document.text.c_str(), document.text.size());
    std::vector<PangoLogAttr> attrs(characters + 1);
    pango_get_log_attrs(document.text.c_str(), document.text.size(), -1,
                        pango_language_get_default(), attrs.data(), attrs.size());
    std::vector<size_t> legal;
    size_t byte = 0;
    for (size_t i = 0; i < attrs.size(); ++i) {
        if (attrs[i].is_cursor_position)
            boundaries.push_back(byte);
        if (attrs[i].is_line_break && attrs[i].is_cursor_position)
            legal.push_back(byte);
        if (byte < document.text.size())
            byte = g_utf8_next_char(document.text.c_str() + byte) - document.text.c_str();
    }
    const auto mentions =
        annotateNicksWithLinks(model, buffer, document, author, links, matchedNick);
    const auto accent = emphasizeMention ? themeForegroundColor("primary") : Color{};
    const auto network = emphasizeMention ? model.networks.find(buffer.server) : model.networks.end();
    const std::string_view mapping =
        network == model.networks.end() ? std::string_view("rfc1459") : network->second.caseMapping;
    auto pieces = [&](size_t begin, size_t end, float y, bool emit) {
        float x = 0;
        for (const auto &run : document.runs) {
            size_t at = std::max(begin, run.start);
            const size_t finish = std::min(end, run.end);
            TextFont font = baseFont;
            if (run.style.bold)
                font.weight = FontWeight::Bold;
            if (run.style.monospace)
                font.family = "JetBrains Mono";
            const auto weight = font.weight;
            while (at < finish) {
                size_t next = finish;
                const RichLink *link = nullptr;
                for (const auto &candidate : links) {
                    if (candidate.start <= at && at < candidate.end) {
                        link = &candidate;
                        next = std::min(next, candidate.end);
                        break;
                    }
                    if (candidate.start > at) {
                        next = std::min(next, candidate.start);
                        break;
                    }
                }
                const std::string *nick = nullptr;
                if (!link)
                    for (const auto &mention : mentions) {
                        if (mention.begin <= at && at < mention.end) {
                            nick = &mention.nick;
                            next = std::min(next, mention.end);
                            break;
                        }
                        if (mention.begin > at) {
                            next = std::min(next, mention.begin);
                            break;
                        }
                    }
                const auto &style = run.style;
                const bool ownMention =
                    emphasizeMention && nick && sameNick(*nick, matchedNick, mapping);
                font.weight = ownMention ? std::max(weight, FontWeight::SemiBold) : weight;
                const auto display = std::string_view(document.text).substr(at, next - at);
                auto text = markup(display, style, link != nullptr);
                const auto metrics = renderer.measureText(text, size, font, 0, 1, TextAlign::Start,
                                                          TextEllipsize::End, true);
                const float cellWidth = metrics.width;
                if (emit) {
                    const float top = std::min(metrics.top, metrics.inkTop);
                    const float bottom = std::max(metrics.bottom, metrics.inkBottom);
                    std::array<std::optional<Color>, 2> ink{style.foreground, style.foreground};
                    if (ownMention && !style.foreground && !style.reverse)
                        for (size_t hover = 0; hover < ink.size(); ++hover)
                            ink[hover] = themePairedForeground(
                                style.background.value_or(backgrounds[hover]), accent);
                    else if (!style.foreground && nick && !style.reverse)
                        for (size_t hover = 0; hover < ink.size(); ++hover)
                            ink[hover] =
                                nickTextColor(model, *nick, buffer.server,
                                              style.background.value_or(backgrounds[hover]));
                    else if (!style.foreground && style.background)
                        ink.fill(themePairedForeground(*style.background, normal));
                    result.fragments.push_back({std::move(text),
                                                link ? link->url : std::string{},
                                                font,
                                                ink,
                                                x,
                                                y,
                                                cellWidth,
                                                bottom - top,
                                                -top,
                                                link ? link->start : absent,
                                                at,
                                                next,
                                                {},
                                                false,
                                                nick ? *nick : std::string{},
                                                0,
                                                style.background
                                                    ? markup(display, style, link != nullptr, false)
                                                    : std::string{}});
                }
                x += cellWidth;
                at = next;
            }
        }
        return x;
    };
    size_t begin = 0;
    float y = 0;
    do {
        const auto explicitEnd = document.text.find('\n', begin);
        const size_t paragraphEnd =
            explicitEnd == std::string::npos ? document.text.size() : explicitEnd;
        auto first = std::upper_bound(boundaries.begin(), boundaries.end(), begin);
        auto last = std::upper_bound(first, boundaries.end(), paragraphEnd);
        size_t count = last - first;
        if (columns > 0)
            count = std::min(count, size_t(columns));
        size_t low = 0, high = count;
        while (low < high) {
            const size_t middle = low + (high - low + 1) / 2;
            if (pieces(begin, first[middle - 1], 0, false) <= width)
                low = middle;
            else
                high = middle - 1;
        }
        size_t end = count ? first[low ? low - 1 : 0] : begin;
        if (end < paragraphEnd) {
            const auto word = std::upper_bound(legal.begin(), legal.end(), end);
            if (word != legal.begin() && *std::prev(word) > begin)
                end = *std::prev(word);
        }
        // Keep soft-wrap spaces in the logical line, not as painted or synthetic text.
        size_t paintedEnd = end;
        if (end < paragraphEnd) {
            auto spaceBoundary = std::lower_bound(boundaries.begin(), boundaries.end(), end);
            auto paintedBoundary = spaceBoundary;
            while (paintedEnd > begin && document.text[paintedEnd - 1] == ' ' &&
                   paintedBoundary != boundaries.begin() &&
                   *std::prev(paintedBoundary) == paintedEnd - 1) {
                --paintedEnd;
                --paintedBoundary;
            }
            while (end < paragraphEnd && document.text[end] == ' ' &&
                   std::next(spaceBoundary) != boundaries.end() &&
                   *std::next(spaceBoundary) == end + 1) {
                ++end;
                ++spaceBoundary;
            }
        }
        const size_t startFragment = result.fragments.size();
        const float lineWidth = pieces(begin, paintedEnd, y, true);
        float ascent = 0, descent = 0;
        for (size_t i = startFragment; i < result.fragments.size(); ++i) {
            const auto &fragment = result.fragments[i];
            ascent = std::max(ascent, fragment.baseline);
            descent = std::max(descent, fragment.height - fragment.baseline);
        }
        const float height = std::max(minimumLine, ascent + descent);
        const float baseline = ascent + (height - ascent - descent) * .5f;
        for (size_t i = startFragment; i < result.fragments.size(); ++i) {
            result.fragments[i].baseline = baseline;
            result.fragments[i].height = height;
        }
        result.lines.push_back({y, height, startFragment, result.fragments.size(), begin, end});
        result.width = std::max(result.width, lineWidth);
        y += height;
        if (end == document.text.size())
            break;
        begin = end == paragraphEnd ? end + 1 : end;
    } while (begin <= document.text.size());
    result.height = y;
    return result;
}

// Heights remain double precision. Updating one visible wrap is O(log n), not a
// suffix walk through a 100,000-message history; no offscreen text is shaped.
struct HeightIndex {
    std::vector<double> tree{0};
    constexpr void clear() { tree.assign(1, 0); }
    constexpr double prefix(size_t count) const {
        double value = 0;
        for (; count; count -= count & -count)
            value += tree[count];
        return value;
    }
    constexpr void append(double height) {
        const size_t n = tree.size();
        const size_t first = n - (n & -n);
        tree.push_back(height + prefix(n - 1) - prefix(first));
    }
    constexpr void add(size_t index, double delta) {
        for (++index; index < tree.size(); index += index & -index)
            tree[index] += delta;
    }
    constexpr size_t at(double offset) const {
        size_t index = 0, step = 1;
        while (step < tree.size())
            step <<= 1;
        for (step >>= 1; step; step >>= 1) {
            const size_t next = index + step;
            if (next < tree.size() && tree[next] <= offset) {
                offset -= tree[next];
                index = next;
            }
        }
        return std::min(index, tree.size() - 1);
    }
};
static_assert([] {
    HeightIndex heights;
    heights.append(12.5);
    heights.append(40);
    heights.append(7.5);
    if (heights.prefix(3) != 60 || heights.at(12.5) != 1 || heights.at(59.9) != 2)
        return false;
    heights.add(0, 5);
    heights.append(10);
    return heights.prefix(4) == 75 && heights.at(17.4) == 0 && heights.at(65) == 3;
}());

bool nativeFocus(const Node &node, bool includeHidden = false) {
    if (!includeHidden && !node.visible())
        return false;
    if (const auto *area = dynamic_cast<const InputArea *>(&node); area && area->focused())
        return true;
    return std::any_of(
        node.children().begin(), node.children().end(),
        [includeHidden](const auto &child) { return nativeFocus(*child, includeHidden); });
}
bool contextKey(const InputArea::KeyData &key) {
    return key.pressed && !key.preedit &&
           ((key.sym == XKB_KEY_Menu && key.modifiers == 0) ||
            (key.sym == XKB_KEY_F10 && (key.modifiers == 0 || key.modifiers == KeyMod::Shift)));
}
void cancelMessagePresses(Node &node) {
    if (auto *area = dynamic_cast<InputArea *>(&node))
        area->dispatchCancel();
    for (const auto &child : node.children())
        cancelMessagePresses(*child);
}
std::optional<std::string> remappedMessageFocusKey(std::string_view key, std::string_view oldPrefix,
                                                   std::string_view newPrefix) {
    if (!key.starts_with(oldPrefix))
        return {};
    std::string result;
    result.reserve(newPrefix.size() + key.size() - oldPrefix.size());
    result.append(newPrefix).append(key.substr(oldPrefix.size()));
    return result;
}
void remapMessageFocusKeys(Node &node, std::string_view oldPrefix, std::string_view newPrefix) {
    if (auto *area = dynamic_cast<InputArea *>(&node))
        if (auto key = remappedMessageFocusKey(area->tabFocusKey(), oldPrefix, newPrefix))
            area->setTabFocusKey(std::move(*key));
    for (const auto &child : node.children())
        remapMessageFocusKeys(*child, oldPrefix, newPrefix);
}

TextFont messagePrefixFont(bool action) {
    auto font = themeMessageFont();
    font.weight = action ? FontWeight::Normal : FontWeight::SemiBold;
    return font;
}

void setTextFont(auto &node, const TextFont &font) {
    if (node.font().family != font.family)
        node.setFontFamily(font.family);
    if (node.font().features != font.features)
        node.setFontFeatures(font.features);
    if (node.font().weight != font.weight)
        node.setFontWeight(font.weight);
}

void setMessageButtonFont(Button &button, float size) {
    button.setFontSize(size);
    setTextFont(*button.label(), themeMessageFont());
}

struct Geometry {
    PresentationMetrics metrics{};
    float scale = 1, font = 16, controlFont = 14, metadataFont = 14, activityFont = 12, timeFont = 11,
          timeGutter = 0, nickGutter = 0, clockWidth = 0, chatWidth = 0, cornerRadius = 0;
    float activityClockWidth = 0;
    TextFont nickStyle, timeStyle, dateStyle;
    const char *dateFormat = chatDateFormats[0].pattern;
    float messageSpacing = 0;
    bool twelveHour = false, seconds = false;
    float header = 20, footer = 14, quote = 24, reaction = 29, day = 36, unread = 30;
    float bodyLine = 0, nickLine = 0, nickHeader = 0, activityLine = 0, metadataHeader = 0;
    float verticalPadding = 0, proseWidth = std::numeric_limits<float>::infinity();
    bool conversation = false, channel = false, inlineChannel = false, reading = false;
    bool bubbles = false, avatars = false, timestamps = false, tight = false;
    std::string key;
    size_t presentationLength = 0;
    std::string_view presentation() const {
        return std::string_view(key).substr(0, presentationLength);
    }
    FurnaceScale furnaceScale() const {
        return {scale, font / (reading ? 16.f : metrics.fontSize)};
    }
    bool groupsByMinute() const { return conversation && !inlineChannel; }
    bool dense() const { return !bubbles; }
    float spacing(bool presence) const { return presence ? 0 : messageSpacing; }
    float rowGap(bool presence) const {
        return (presence ? 2.f : metrics.groupedGap) * scale + spacing(presence);
    }
    float groupGap(bool presence, bool grouped) const {
        return !presence && !grouped ? (metrics.rowGap - metrics.groupedGap) * scale : 0;
    }
    float channelPrefix() const { return inlineChannel ? timeGutter + nickGutter + 8 * scale : 0; }
    float padding(bool presence) const { return presence ? 0 : metrics.padding * scale; }
    float paddingY(bool presence) const { return presence ? 0 : verticalPadding * scale; }
    float chipPadding() const { return (tight ? 4 : 6) * scale; }
    float chipPaddingY() const { return scale; }
    float stackedHeaderGap() const { return (reading ? 3 : 4) * scale; }
    bool ownNickPill(const Message &entry) const {
        return inlineChannel && entry.own && !entry.action;
    }
    float activityPadding() const { return (tight ? 6 : 8) * scale; }
    float activityPaddingY() const { return 2 * scale; }
    float activityClockFont() const { return activityFont * (5.f / 6); }
    float activityClockGap() const { return 8 * scale; }
    float activityClockExtent(bool shown) const {
        return shown ? activityClockWidth + activityClockGap() : 0;
    }
    float activityChevron() const { return 16 * scale; }
    float actionMarkerSize() const { return std::round(.8f * font); }
    float actionMarkerWidth(float available) const {
        const float width = actionMarkerSize() + 3 * scale;
        return width + 1 <= available ? width : 0;
    }
    float footerGap() const { return (tight ? 1 : 2) * scale; }
    float statusSize() const { return 12 * scale; }
    float markSize() const { return 10 * scale; }
    float statusGap() const { return 4 * scale; }
    bool failureBelow(const Message &entry, bool grouped) const {
        return !bubbles && grouped && outboxFailure(entry);
    }
    bool footerVisible(const Message &entry, bool showClock) const {
        return bubbles && !entry.presence && (showClock || sendIndicator(entry));
    }
    float footerWidth(const Message &entry, bool showClock) const {
        const float clock = showClock ? clockWidth : 0;
        const float status = sendIndicator(entry) ? statusSize() : 0;
        return clock + status + (clock > 0 && status > 0 ? statusGap() : 0);
    }
    float footerExtent(const Message &entry, float width, bool showClock) const {
        const float clock =
            showClock ? footer * std::max(1.f, std::ceil(clockWidth / std::max(1.f, width))) : 0;
        const float status = sendIndicator(entry) ? statusSize() : 0;
        return clock > 0 && status > 0 && footerWidth(entry, showClock) > width
                   ? clock + statusGap() + status
                   : std::max(clock, status);
    }
    float avatarLane(bool presence) const {
        // Compact avatars share the author header instead of narrowing the reading column.
        return bubbles && avatars && !presence && !tight ? (metrics.avatarSize + 10) * scale : 0;
    }
    float authorAvatarInset() const {
        return bubbles && tight && avatars ? (metrics.avatarSize + 2) * scale : 0;
    }
    float compactAvatarSize() const { return channel && avatars ? metrics.avatarSize * scale : 0; }
    float compactAvatarInset() const {
        const float size = compactAvatarSize();
        return size > 0 ? size + 6 * scale : 0;
    }
    float stackedAvatarY(float prefixHeight) const {
        return std::max(0.f, (prefixHeight - compactAvatarSize()) * .5f);
    }
    float prefixWidth(bool presence) const {
        return presence  ? timeGutter
               : channel ? (inlineChannel ? channelPrefix() : compactAvatarInset())
               : dense() ? timeGutter
                         : 0;
    }
    float leftInset(bool presence) const {
        return (conversation && !presence ? (channel ? 22.f : 18.f) : metrics.inset) * scale;
    }
    float sideInsets(bool presence) const { return leftInset(presence) + metrics.inset * scale; }
    float bodyWidth(float width, bool presence) const {
        const float minimum = channel && !presence ? 1.f : 32.f;
        const float available =
            std::max(minimum, width - sideInsets(presence) - avatarLane(presence));
        const float surface =
            presence
                ? available
                : std::min(available, std::max(240 * scale, available * metrics.widthFraction));
        return std::max(minimum, surface - 2 * padding(presence) - prefixWidth(presence));
    }
    bool nickVisible(bool grouped, bool presence) const { return !presence && !grouped; }
    bool stackedPrefix(bool grouped, bool presence) const {
        return channel && !inlineChannel && nickVisible(grouped, presence);
    }
    bool authorHeader(bool grouped, bool presence) const {
        return (bubbles && nickVisible(grouped, presence)) || stackedPrefix(grouped, presence);
    }
};
Geometry geometry(Renderer &renderer, const Buffer &buffer, const Model &model, float width,
                  float height, float chatWidth) {
    Geometry result;
    result.chatWidth = chatWidth;
    result.metrics = presentationMetrics();
    result.scale = themeScale();
    result.cornerRadius = Style::radiusLg * result.scale;
    const auto layout = messageLayout(model.settings, buffer);
    result.bubbles = layout == MessageLayout::Bubbles;
    result.conversation = buffer.kind == "channel" || buffer.kind == "query";
    result.reading = layout != MessageLayout::Irc;
    result.channel = !result.bubbles && result.conversation;
    result.tight = result.bubbles && (width < 400 * result.scale || height < 180 * result.scale);
    if (result.bubbles) {
        result.metrics.padding = result.tight ? 6 : 12;
        result.metrics.widthFraction = result.tight ? .96f : .90f;
    }
    if (result.tight) {
        result.metrics.inset = 4;
        result.metrics.headerHeight = 18;
        result.metrics.avatarSize = std::min(result.metrics.avatarSize, 24.f);
    }
    if (result.dense()) {
        result.metrics.padding = 0;
        result.metrics.rowGap = result.channel ? 10 : 12;
        result.metrics.groupedGap = result.channel ? 4 : 5;
        result.metrics.widthFraction = 1;
    }
    result.verticalPadding = result.tight ? 4 : result.bubbles ? 6 : result.metrics.padding;
    result.font = messageTextSize(model.settings, buffer);
    // Native layout leading can exceed the font's clipping-only extent.
    const float messageScale = result.furnaceScale().chat;
    result.activityFont = 12 * messageScale;
    const auto activityStrut =
        renderer.measureText("Mg", result.activityFont, themeMessageFont(), 0, 1);
    result.activityLine = std::max(1.f, activityStrut.bottom - activityStrut.top);
    const auto bodyStrut = renderer.measureText("Mg", result.font, themeMessageFont(), 0, 1);
    result.bodyLine =
        std::max(result.reading ? 23 * messageScale : 1.f, bodyStrut.bottom - bodyStrut.top);
    if (result.conversation && model.settings.messageWrapColumns > 0) {
        constexpr std::string_view sample = "The quick brown fox jumps over the lazy dog.";
        const float average = renderer.measureText(sample, result.font, themeMessageFont()).width /
                              float(sample.size());
        if (average > 0)
            result.proseWidth = average * model.settings.messageWrapColumns * .875f;
    }
    result.controlFont = 14 * result.scale;
    result.metadataFont = 14 * messageScale;
    if (result.bubbles) {
        result.nickStyle = themeMessageFont();
        result.nickStyle.weight = FontWeight::Bold;
        const auto nickStrut =
            renderer.measureText("Mg", result.metadataFont, result.nickStyle, 0, 1);
        result.nickLine = std::max(1.f, nickStrut.bottom - nickStrut.top);
        result.nickHeader = result.nickLine + 5 * result.scale;
    }
    result.timeFont = 12 * messageScale;
    result.timeStyle = themeMessageFont();
    if (!result.timeStyle.features.empty())
        result.timeStyle.features += ',';
    result.timeStyle.features += "tnum=1";
    if (result.bubbles) {
        const auto footerStrut =
            renderer.measureText("Mg", result.timeFont, result.timeStyle, 0, 1);
        result.footer = std::max(1.f, footerStrut.bottom - footerStrut.top);
    } else
        result.footer = 0;
    result.timestamps = model.settings.timestamps;
    const auto &appearance = model.settings.chatAppearance;
    result.messageSpacing = std::clamp(appearance.spacing, messageSpacingMin, messageSpacingMax) *
                            result.scale;
    result.twelveHour = appearance.twelveHour;
    result.seconds = appearance.seconds;
    const auto date = std::ranges::find(chatDateFormats, appearance.dateFormat, &ChatDateFormat::id);
    if (date != std::end(chatDateFormats))
        result.dateFormat = date->pattern;
    result.dateStyle = themeMessageFont();
    result.dateStyle.weight = FontWeight::Medium;
    result.avatars = model.settings.avatars && model.settings.avatarStyle != "none";
    if (result.tight && result.avatars)
        result.nickHeader = std::max(result.nickHeader, result.metrics.avatarSize * result.scale);
    if (result.timestamps) {
        for (const auto digit : std::string_view("0123456789-")) {
            std::string text(activityClockPrefix);
            text += {digit, digit, ':', digit, digit};
            if (result.seconds)
                text += ":" + std::string(2, digit);
            const auto measureClock = [&] {
                const auto clock = std::string_view(text).substr(activityClockPrefix.size());
                result.activityClockWidth = std::max(
                    result.activityClockWidth,
                    std::ceil(renderer.measureText(text, result.activityClockFont(), result.timeStyle)
                                  .width));
                result.clockWidth = std::max(
                    result.clockWidth,
                    std::ceil(renderer.measureText(clock, result.timeFont, result.timeStyle).width));
            };
            if (result.twelveHour && digit != '-') {
                text += " AM";
                measureClock();
                text[text.size() - 2] = 'P';
            }
            measureClock();
        }
        result.timeGutter = std::max(44 * result.scale, result.clockWidth + 8 * result.scale);
    }
    result.header = std::max((result.dense() ? 18 : result.metrics.headerHeight) * result.scale,
                             renderer.fontRowExtent(result.controlFont, themeMessageFont()));
    result.metadataHeader =
        std::max((result.dense() ? 18 : result.metrics.headerHeight) * result.scale,
                 renderer.fontRowExtent(result.metadataFont, themeMessageFont()));
    if (result.tight) {
        // Keep body and footer fonts intact; decorative padding yields on short viewports.
        const float paddingBudget = height - 2 * result.bodyLine - result.nickHeader -
                                    2 * result.metrics.rowGap * result.scale -
                                    2 * (result.footer + result.footerGap());
        result.verticalPadding = std::clamp(paddingBudget / (3 * result.scale), 0.f, 4.f);
    }
    result.quote = std::max(24 * result.scale, result.metadataHeader + 4 * result.scale);
    result.reaction = std::max(37 * result.scale, result.metadataHeader + 10 * result.scale);
    result.day = std::max(36 * result.scale, result.header + 16 * result.scale);
    result.unread = std::max(30 * result.scale, result.header + 10 * result.scale);
    if (result.channel) {
        result.metrics.avatarSize = 20;
        const float available = std::max(1.f, width - result.sideInsets(false));
        const float nickAdornment = result.compactAvatarInset() + 2 * result.chipPadding();
        const auto actorFont = messagePrefixFont(false);
        const float preferredNick =
            renderer.measureText("MMMMMMMMM", result.metadataFont, actorFont).width + nickAdornment;
        const float minimumNick =
            renderer.measureText("MMMMM", result.metadataFont, actorFont).width + nickAdornment;
        const float minimumBody =
            std::max(144 * result.scale,
                     renderer.measureText("MMMMMMMMMMMM", result.font, themeMessageFont()).width);
        const float prefix = result.timeGutter + 8 * result.scale;
        const float remaining = available - minimumBody - prefix;
        const float inlineNick = std::min(preferredNick, remaining);
        const float limit = available / 3 - prefix;
        result.inlineChannel =
            layout != MessageLayout::Stacked && inlineNick >= minimumNick && inlineNick <= limit;
        if (result.inlineChannel) {
            // Extra nick room is opportunistic; it must not force adaptive IRC to stack.
            const float extra = renderer.measureText("MM", result.metadataFont, actorFont).width;
            result.nickGutter = std::min({preferredNick + extra, remaining, limit});
        } else {
            result.metrics.avatarSize = 24;
            result.nickGutter = available;
            if (result.avatars)
                result.metadataHeader = std::max(result.metadataHeader, result.compactAvatarSize());
        }
    }
    if (result.groupsByMinute()) {
        result.metrics.rowGap = result.bubbles ? 9 : layout == MessageLayout::Stacked ? 12 : 14;
        result.metrics.groupedGap = 3;
    }
    result.key = buffer.kind + "|" + themeMessageFont().family + "|" + themeMessageFont().features +
                 "|" + std::to_string(int(themeMessageFont().weight)) + "|" +
                 std::to_string(result.scale) + "|" + std::to_string(int(layout)) + "|" +
                 std::to_string(result.font) + "|" + std::to_string(result.avatars) + "|" +
                 std::to_string(result.timestamps);
    result.key += "|" + model.settings.nickPalette + "|" + std::to_string(themeRevision()) + "|" +
                  std::to_string(model.settings.messageWrapColumns) + "|" +
                  model.settings.avatarStyle;
    result.key += "|" + std::to_string(result.messageSpacing) + "|" +
                  std::to_string(result.twelveHour) + "|" + std::to_string(result.seconds) +
                  "|" + result.dateFormat;
    if (const auto network = model.networks.find(buffer.server); network != model.networks.end())
        result.key += "|" + network->second.caseMapping + "|" + network->second.nick;
    for (const auto &[nick, color] : model.settings.nickColors)
        result.key += "|" + std::to_string(nick.size()) + ":" + nick + color;
    // Raster-dependent layout measurements can be rebuilt without changing a frozen course.
    result.presentationLength = result.key.size();
    result.key +=
        "|" + std::to_string(result.tight) + "|" + std::to_string(result.verticalPadding) + "|" +
        std::to_string(result.inlineChannel) + "|" + std::to_string(result.timeGutter) + "|" +
        std::to_string(result.nickGutter) + "|" + std::to_string(renderer.textMetricsGeneration()) +
        "|" + std::to_string(renderer.renderScale());
    for (const auto &nick : buffer.nicks)
        result.key += "|" + std::to_string(nick.name.size()) + ":" + nick.name;
    return result;
}
Color denseBackground(const Message &entry, bool hovered) {
    if (hovered)
        return themeSurfaceColor("surface_container_high");
    return typedActivity(entry) ? themeSurfaceColor("surface_container") : rgba(0, 0, 0, 0);
}
Color over(Color base, Color fill) { return withAlpha(lerpColor(base, fill, fill.a), 1.f); }
Color rowBackdrop(const Geometry &g, const Message &entry, bool hovered) {
    auto base = themeConversationBackdrop();
    const bool bubble = g.bubbles && !entry.presence && !entry.action;
    if (bubble)
        base = over(base, themeSurfaceFill(themeMessageBackground(entry.own, false, hovered)));
    else if (typedActivity(entry) || !entry.presence)
        base = over(base, denseBackground(entry, hovered));
    return base;
}

} // namespace

std::vector<NickAnnotation> annotateNicks(const Model &model, const Buffer &buffer,
                                          const IrcDocument &document, std::string_view author) {
    return annotateNicksWithLinks(model, buffer, document, author, detectLinks(document));
}

struct TranscriptView::Impl {
    struct Row {
        std::string key, id, clockLabel, dateLabel;
        float dateWidth = 0, dateHeight = 0;
        double height = 32;
        float gapHeight = 0;
        size_t signature = 0;
        uint64_t revision = 0, focusIdentity = 0;
        double entranceStarted = -1;
        bool measured = false, fragmentsReady = false, day = false, grouped = false, unread = false;
        bool unreadEligible = false;
        bool friendAuthor = false;
        bool mentionHighlight = false;
        std::array<Color, 2> backdrop, bodyInk, metadataInk;
        bool footerStacked = false;
        bool showClock = true;
        bool presence = false;
        bool foolOpen = false, foolFold = false;
        FoolDisplay display = FoolDisplay::Shown;
        bool projected = false, hiddenActivity = false, activitySummary = false,
             activityExpanded = false, activityOpen = false;
        size_t previousVisible = absent, activityBegin = absent, activityEnd = absent;
        size_t activityCount = 0;
        std::string activityLabel;
        float contentWidth = 0, surfaceWidth = 0, prefixWidth = 0, bodyOffset = 0, bodyHeight = 0;
        float emotePrefix = 0;
        std::string quoteAuthor, quoteMarkup;
        Color quoteColor{};
        float quoteWidth = 0, quoteHeight = 0, quoteAuthorHeight = 0, quoteExcerptHeight = 0;
        float selectionWidth = 0;
        std::string previewUrl;
        float previewOffset = 0, previewHeight = 0;
        bool urlReplaced = false;
        float authorWidth = 0, authorCenter = 0, authorHeader = 0, footerWidth = 0,
              footerOffset = 0, footerAscent = 0, footerHeight = 0, clockWidth = 0, clockHeight = 0,
              contentEnd = 0;
        float prefixBaseline = 0, prefixAscent = 0, prefixHeight = 0;
        std::vector<Fragment> fragments;
        std::vector<VisualLine> lines;
        std::optional<MessageSelectionText> selectionText;
        bool selectionGeometryReady = false;
        struct Reaction {
            std::string emoji, label, users;
            float x, y, width;
        };
        std::vector<Reaction> reactions;
    };
    using ArrivalClock = std::chrono::steady_clock;
    struct FurnaceArrival {
        std::uint64_t identity;
        std::size_t hint;
        ArrivalClock::time_point deadline;
    };
    struct Cache {
        std::vector<Row> rows;
        std::unordered_map<std::string, size_t> keys, ids;
        HeightIndex heights;
        Geometry geometry;
        float width = 0, header = 0, scroll = 0;
        size_t divider = absent;
        int unreadCount = 0;
        std::string marker, newest, readKey, readTime;
        std::string policy;
        std::string foolPolicy;
        decltype(Settings::foolRules) revealedFoolRules;
        decltype(Settings::bufferFools) revealedBufferFools;
        FoolDisplay revealedFoolDisplay = FoolDisplay::Minimized;
        std::string revealedFoolMapping, revealedFoolServer, revealedFoolTarget;
        bool following = true, windowActive = false, initialized = false;
        bool historyDemandActive = false;
        std::set<std::string> historyDemandKeys;
        struct GapApproach {
            uint64_t identity, navigation;
        };
        std::unordered_map<int64_t, GapApproach> gapDemandAnchors;
        uint64_t gapNavigation = 0;
        PresenceMode projectedPresence = PresenceMode::Smart;
        uint64_t participationRevision = 0;
        std::string smartCaseMapping = "rfc1459";
        uint64_t mediaParticipationRevision = 0;
        size_t projectionFrom = 0;
        // Arrivals observed before a focus reveal settles are resolved against its final offset.
        int unseen = 0, pendingArrivals = 0;
        double lastRead = 0;
        uint64_t revision = 1;
        std::optional<uint64_t> messagesRevision;
        std::vector<size_t> materialized;
        std::vector<size_t> prepared;
        std::vector<size_t> arrivals;
        std::vector<FurnaceArrival> furnaceArrivals;
        std::unordered_map<std::string, double> reactionTimes;
        std::vector<bool> smartEligible;
        std::unordered_map<std::string, std::deque<int64_t>> smartActivity;
        struct GapPlacement {
            int64_t id;
            size_t row;
            bool unavailable;
            float offset;
        };
        std::vector<GapPlacement> gaps;
        std::string gapKey;
    };
    struct Slot {
        InputArea *area = nullptr;
        MaterialNode *material = nullptr;
        IonBreachNode *breach = nullptr;
        RectNode *dense = nullptr, *focusRing = nullptr;
        Node *content = nullptr, *decorations = nullptr, *body = nullptr, *rowClip = nullptr;
        MediaPreviewCard *preview = nullptr;
        struct BodyText {
            TextNode *node;
            std::array<std::optional<Color>, 2> color;
        };
        std::vector<BodyText> text;
        std::vector<RectNode *> selectionRects;
        float bodyX = 0;
        Label *leadingNick = nullptr;
        std::vector<std::pair<Label *, std::array<Color, 2>>> labelInk;
        TextNode *channelTime = nullptr;
        TextNode *bubbleTime = nullptr;
        RectNode *nickChip = nullptr, *mentionRail = nullptr;
        Label *nickChipText = nullptr, *mentionMarker = nullptr;
        Label *quoteAuthor = nullptr, *quoteExcerpt = nullptr;
        RectNode *quoteCard = nullptr, *quoteRail = nullptr;
        Glyph *friendBadge = nullptr;
        Image *actionMarker = nullptr;
        bool avatarSprite = false;
        TextNode *avatarInitial = nullptr;
        struct FuseCheck {
            InputArea *area = nullptr;
            Node *clip = nullptr;
            RectNode *arc = nullptr, *shortArm = nullptr, *longArm = nullptr;
            Spinner *spinner = nullptr;
            Glyph *error = nullptr;
            std::array<Color, 2> ink;
            SendStatus status = SendStatus::None;
            double started = -1;
        } mark;
        RectNode *avatarBackground = nullptr;
        std::vector<std::pair<RectNode *, std::string_view>> roleRects;
        struct ReactionControl {
            Button *button;
            float x, y;
        };
        std::vector<ReactionControl> reactions;
        float pressX = 0, pressY = 0;
        bool clickArmed = false;
        std::string key, buffer;
        size_t index = 0;
        uint64_t revision = 0, focusIdentity = 0;
        std::optional<uint64_t> messagesRevision;
        std::string avatarStyle, avatarMapping;
        Color avatarColor{};
        std::string policy, sourceCaption;
        void updateFocusKey() {
            const std::string entryKey = "entry:" + std::to_string(focusIdentity);
            std::string identity = std::to_string(buffer.size());
            identity.reserve(identity.size() + 1 + buffer.size() + entryKey.size());
            identity += ':';
            identity += buffer;
            identity += entryKey;
            area->setTabFocusKey(std::move(identity));
        }
        std::string actionFocusKey(std::string_view role, std::string_view payload,
                                   size_t occurrence = absent) const {
            constexpr std::string_view marker = "action:";
            const std::string position = occurrence == absent ? "" : std::to_string(occurrence);
            const std::string entryKey = "entry:" + std::to_string(focusIdentity);
            const std::array<std::string_view, 5> parts{buffer, entryKey, role, payload, position};
            std::array<std::string, 5> lengths;
            size_t capacity = marker.size();
            for (size_t i = 0; i < parts.size(); ++i) {
                lengths[i] = std::to_string(parts[i].size());
                capacity += lengths[i].size() + 1 + parts[i].size();
            }
            std::string identity;
            identity.reserve(capacity);
            for (size_t i = 0; i < parts.size(); ++i) {
                identity += lengths[i];
                identity += ':';
                identity += parts[i];
                if (i == 0)
                    identity += marker;
            }
            return identity;
        }
    };
    struct TextEndpoint {
        uint64_t identity = 0;
        size_t byte = 0, hint = absent;
    };
    struct TextRange {
        std::string buffer;
        TextEndpoint anchor, focus;
    };
    struct OrderedTextRange {
        size_t first, last;
        TextEndpoint begin, end;
    };
    struct TextDrag {
        bool armed = false, active = false;
        uint64_t owner = 0, suppressedClick = 0;
        float pressX = 0, pressY = 0, x = 0, y = 0;
        double lastScroll = 0;
    };
    TranscriptView &view;
    Model &model;
    PaneState &pane;
    FurnaceSurface *game = nullptr;
    FurnaceSessions *gameBank = nullptr;
    Node *gameHud = nullptr;
    std::function<void(bool)> gameLeave;
    bool gamePresent = false, gameWindowActive = false;
    Node *chatLayer = nullptr;
    std::vector<MessageSelectionRect> gameCells;
    TextClipboard &clipboard;
    UiCommand command;
    FocusPane focus;
    ScrollView *scroll = nullptr;
    Scrollbar *historyScrollbar = nullptr;
    Timer scrollbarIdle;
    Timer furnacePreviewWait;
    std::optional<ArrivalClock::time_point> furnaceDeadline;
    AnimationManager::Id scrollbarFade = 0;
    bool scrollbarCaptured = false, scrollbarActivity = false, focusScrollActivity = false;
    Node *canvas = nullptr;
    Button *history = nullptr, *unseen = nullptr;
    struct GapControl {
        Button *button;
        std::string source;
        int64_t id = 0;
    };
    std::vector<GapControl> gapButtons;
    Label *empty = nullptr;
    Node *typing = nullptr;
    Node *typingReveal = nullptr;
    InputArea *keys = nullptr;
    InputDispatcher *dispatcher = nullptr;
    std::optional<InputDispatcher::TabFocusSnapshot> actionFocus;
    bool restoringActionFocus = false;
    std::vector<Slot> slots;
    std::unordered_map<std::string, Cache> caches;
    std::string active, composerFocusKey;
    Cache *cache = nullptr;
    bool arranging = false, readEligible = false, windowActive = false, switched = false;
    std::optional<std::pair<double, double>> preparedScrollRange;
    bool scrollHoverPending = false;
    struct LayoutInputs {
        uint64_t theme, metrics, mentions;
        float renderScale, scale, textSize;
        MessageLayout layout;
        PresenceMode presence;
        int wrapColumns;
        ChatAppearance chatAppearance;
        bool timestamps, avatars, foolUnread, motion, historyReady, historyPending;
        bool operator==(const LayoutInputs &) const = default;
    };
    std::optional<LayoutInputs> lastLayoutInputs;
    std::string lastAvatarStyle, lastNickPalette, lastGapState;
    TextFont lastMessageFont;
    decltype(Settings::nickColors) lastNickColors;
    std::vector<std::string> lastNickNames;
    uint64_t breachRow = 0;
    double lastBreachArrival = -1, breachAfter = -1;
    float replyInset = 0;
    AnimationManager::Id typingAnimation = 0;
    float typingExpansion = 0, typingTarget = 0, typingSpeed = 0;
    bool typingActive = false, typingGeometryReady = false;
    std::optional<std::string> focusRevealTarget;
    bool popupOwned = false;
    uint64_t popupGeneration = 0;
    std::string popupPolicy;
    uint64_t selectedIdentity = 0, navigationRevealIdentity = 0;
    uint64_t sourceJumpIdentity = 0;
    size_t selectedIndexHint = absent;
    std::string jumpTarget;
    std::shared_ptr<int> alive = std::make_shared<int>(0);
    std::function<void(std::string, std::optional<InputArea::PointerData>)> onNickMenu;
    std::function<bool(std::string_view, std::string_view)> onQuote;
    void nickMenu(const std::string &buffer, const std::string &nick,
                  std::optional<InputArea::PointerData> pointer = {}, uint64_t identity = 0) {
        if (buffer != active || !readableIdentity(identity))
            return;
        const auto found = model.buffers.find(buffer);
        const auto index = identityIndex(identity);
        if (found == model.buffers.end() || index >= found->second.messages.size())
            return;
        if (found->second.kind == "mentions" || found->second.kind == "search") {
            openOriginal(buffer, cache->rows[index].key);
            return;
        }
        const auto value = "nick:" + buffer + "\n" + nick;
        if (onNickMenu)
            onNickMenu(value, pointer);
        else
            command(value);
    }
    struct TypingAvatar {
        RectNode *background = nullptr;
        Label *initial = nullptr;
        Image *image = nullptr;
        NativeAvatarLabelPlacement placement;
        std::string nick, mapping, style;
        Color color{};
    };
    std::vector<std::string> typingParticipants;
    std::array<Label *, 2> typingNicks{};
    std::array<Color, 2> typingNickColors{};
    std::string typingColorKey;
    Label *typingPhrase = nullptr;
    std::array<TypingAvatar, 3> typingAvatars{};
    Node *typingPaint = nullptr;
    Button *typingOverflow = nullptr;
    std::array<RectNode *, 3> typingDots{};
    Node *typingList = nullptr;
    InputArea *typingDismiss = nullptr;
    RectNode *typingListSurface = nullptr;
    Label *typingListTitle = nullptr;
    ScrollView *typingListScroll = nullptr;
    bool typingListOpen = false;
    bool typingOverflowInteractive = true;
    size_t typingShown = absent, typingRemaining = absent;
    BufferTitleLine *mentionHost = nullptr;
    std::string mentionCursorBuffer, mentionCursor;
    uint64_t mentionSelectionIdentity = 0;
    double effectsTick = -1;
    MediaPreviewController *mediaController = nullptr;
    Renderer *selectionRenderer = nullptr;
    std::optional<TextRange> selectedText;
    bool keyboardSelection = false;
    TextDrag textDrag;
    bool autoscrolling = false;
    float autoscrollAnchor = 0, autoscrollPointer = 0;
    double autoscrollTime = 0;
    std::vector<MessageSelectionRect> selectionScratch;

    bool effectivelyVisible() const {
        for (const Node *node = &view; node; node = node->parent())
            if (!node->visible())
                return false;
        return true;
    }
    void rememberActionFocus(Slot &slot, Node &content) {
        if (!dispatcher || actionFocus || pane.focusComposer || slot.buffer != active ||
            !effectivelyVisible())
            return;
        for (Node *node = dispatcher->focusedArea(); node; node = node->parent())
            if (node == &content) {
                actionFocus = dispatcher->captureTabFocus();
                dispatcher->setFocus(nullptr);
                return;
            }
    }
    bool restoreActionFocus() {
        if (!actionFocus)
            return false;
        auto saved = std::move(*actionFocus);
        actionFocus.reset();
        if (!dispatcher || dispatcher->focusedArea() || pane.focusComposer ||
            !effectivelyVisible() || view.width() <= 0 || view.height() <= 0)
            return false;
        restoringActionFocus = true;
        dispatcher->restoreTabFocus(std::move(saved));
        if (!dispatcher->focusedArea())
            dispatcher->setFocus(keys);
        restoringActionFocus = false;
        return dispatcher->focusedArea() != nullptr;
    }
    void cancelFocusReveal() {
        focusScrollActivity = false;
        sourceJumpIdentity = 0;
        if (focusRevealTarget) {
            focusRevealTarget.reset();
            scroll->cancelPendingScrollRequests();
        }
    }
    bool olderHistoryInReach(float offset) const {
        return cache->historyDemandActive && history->visible() && offset <= history->height();
    }
    bool scrollPreparedRows(float offset) {
        if (!preparedScrollRange || offset < preparedScrollRange->first ||
            offset > preparedScrollRange->second || view.layoutDirty() || switched ||
            pane.following || cache->following || pane.unseen != cache->unseen ||
            focusRevealTarget || actionFocus || selectedIdentity || selectedText ||
            textDrag.armed || navigationRevealIdentity || !jumpTarget.empty() || popupOwned ||
            typingActive || typingExpansion > 0 || olderHistoryInReach(offset))
            return false;
        const auto *buffer = current();
        if (!buffer || active != pane.buffer || !buffer->historyState.gaps.empty() ||
            buffer->messagesRevision != cache->messagesRevision ||
            buffer->messages.size() != cache->rows.size() || buffer->readMarker != cache->marker ||
            buffer->unread != cache->unreadCount ||
            buffer->participationRevision != cache->participationRevision ||
            !revealPolicyCurrent(*buffer) || !lastLayoutInputs ||
            lastLayoutInputs->theme != themeRevision() ||
            lastLayoutInputs->metrics != selectionRenderer->textMetricsGeneration() ||
            lastLayoutInputs->renderScale != selectionRenderer->renderScale())
            return false;
        if (dispatcher) {
            for (const Node *node = dispatcher->focusedArea(); node; node = node->parent())
                if (node == &view)
                    return false;
            for (const Node *node :
                 {dispatcher->capturedArea(), dispatcher->pendingTouchPressArea()})
                for (; node; node = node->parent())
                    if (node == canvas)
                        return false;
        }
        const auto viewport = viewportBounds();
        if (!viewport)
            return false;
        // The native translation already moved paint and pointer hit boxes.
        const float right = viewport->x + viewport->width, bottom = viewport->y + viewport->height;
        for (const auto &slot : slots)
            if (slot.area->visible() && slot.material) {
                if (slot.clickArmed || slot.area->pressed())
                    return false;
                float l, t, r, b;
                Node::transformedBounds(slot.material, l, t, r, b);
                slot.area->setExcludeSubtreeFromTabOrder(
                    !slot.area->hitTestVisible() ||
                    std::min(r, right) <= std::max(l, viewport->x) ||
                    std::min(b, bottom) <= std::max(t, viewport->y));
            }
        // Hover can start native control animations; don't dispatch it inside a scroll setter.
        scrollHoverPending = true;
        return true;
    }
    bool validFocusReveal() {
        if (!focusRevealTarget)
            return false;
        const auto *focused = dispatcher ? dispatcher->focusedArea() : nullptr;
        if (!focused || focused->tabFocusKey() != *focusRevealTarget) {
            cancelFocusReveal();
            return false;
        }
        // A removed/recycled row can retain native focus until the next dispatch.
        // Its old native IntoView request must not replace the surviving body anchor.
        for (const Node *node = focused; node; node = node->parent())
            if (!node->visible()) {
                cancelFocusReveal();
                return false;
            }
        return true;
    }
    void settleFocusReveal(bool revealed, bool userInitiated) {
        focusRevealTarget.reset();
        if (!cache)
            return;
        cache->scroll = scroll->scrollOffset();
        if (revealed && userInitiated)
            pane.following = scroll->maxScrollOffset() - cache->scroll <= 1;
        if (pane.following)
            pane.unseen = 0;
        else
            pane.unseen += cache->pendingArrivals;
        cache->pendingArrivals = 0;
    }
    void markRead(const Buffer &buffer) {
        // Read eligibility is host-owned; tail eligibility uses the position actually laid out.
        if (!readEligible || !pane.following || focusRevealTarget || !effectivelyVisible() ||
            view.height() <= 0 || scroll->maxScrollOffset() - scroll->scrollOffset() > 1 ||
            model.now - cache->lastRead <= .5)
            return;
        if (const auto *last = ui_logic::readTarget(buffer))
            if (last->id != cache->readKey || last->time != cache->readTime || buffer.unread > 0) {
                model.actions.push_back({"read", buffer.id, last->id, {}});
                cache->readKey = last->id;
                cache->readTime = last->time;
                cache->lastRead = model.now;
            }
    }

    Impl(TranscriptView &owner, Model &state, PaneState &paneState, TextClipboard &clip,
         UiCommand execute, FocusPane focusPane)
        : view(owner), model(state), pane(paneState), clipboard(clip), command(std::move(execute)),
          focus(std::move(focusPane)) {
        composerFocusKey = "composer:" + std::to_string(pane.id) + ":input";
        view.setClipChildren(true);
        view.setFlexGrow(1);
        chatLayer = view.addChild(std::make_unique<Node>());
        auto scroller = std::make_unique<ScrollView>();
        scroll = scroller.get();
        scroll->setViewportPaddingH(0);
        scroll->setViewportPaddingV(0);
        scroll->setReserveScrollbarGutter(true);
        scroll->setRadius(0);
        scroll->clearFill();
        for (const auto &child : scroll->children())
            if (auto *bar = dynamic_cast<Scrollbar *>(child.get())) {
                historyScrollbar = bar;
                bar->setOpacity(0);
                break;
            }
        scroll->setOnScrollChanged([this](float value) {
            if (cache)
                cache->scroll = value;
            if (!arranging) {
                revealScrollbar();
                if (cache)
                    ++cache->gapNavigation;
                const bool revealingFocus = focusRevealTarget.has_value();
                cancelFocusReveal();
                pane.following = scroll->maxScrollOffset() - value <= 1;
                if (pane.following)
                    pane.unseen = 0;
                if (!autoscrolling)
                    focus(pane.id);
                if (revealingFocus || !scrollPreparedRows(value))
                    view.markLayoutDirty();
            }
        });
        auto body = std::make_unique<InputArea>();
        body->setAcceptedButtons(0);
        body->setFocusable(false);
        body->setTabStop(false);
        body->setOnAxisHandler([this](const InputArea::PointerData &data) {
            cancelAutoscroll();
            if (!cache || data.axis != WL_POINTER_AXIS_VERTICAL_SCROLL)
                return false;
            const float delta = data.scrollDelta(Style::scrollWheelStep);
            if (delta == 0)
                return false;
            const bool towardOlder = delta < 0;
            if (towardOlder && (!cache->historyDemandActive || data.scrollStepStartsGesture()))
                cache->historyDemandKeys.clear();
            cache->historyDemandActive = towardOlder;
            if (const auto *buffer = current();
                buffer && (!buffer->historyState.gaps.empty() ||
                           olderHistoryInReach(scroll->scrollOffset())))
                view.markLayoutDirty();
            return false; // Observe intent even at the clamp; retain native scrolling.
        });
        canvas = body.get();
        scroll->content()->setGap(0);
        scroll->content()->setPadding(0);
        scroll->content()->addChild(std::move(body));
        chatLayer->addChild(std::move(scroller));
        auto keyArea = std::make_unique<InputArea>();
        keys = keyArea.get();
        keys->setFocusable(true);
        keys->setTabStop(true);
        keys->setTabFocusKey("transcript:" + std::to_string(pane.id) + ":keyboard");
        keys->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT, BTN_RIGHT}));
        keys->setOnPress([this](const auto &pointer) {
            if (pointer.pressed && pointer.button == BTN_LEFT)
                clearTextSelection();
            focus(pane.id);
        });
        keys->setOnKeyDown([this](const InputArea::KeyData &key) { handleKey(key); });
        canvas->addChild(std::move(keyArea));
        auto load = std::make_unique<Button>();
        history = load.get();
        history->inputArea()->setTabFocusKey("transcript:" + std::to_string(pane.id) +
                                             ":load-older");
        history->setVariant(ButtonVariant::Ghost);
        history->setTooltip("Load an older local page, then request server history when supported");
        history->setOnClick([this] {
            if (auto *buffer = current(); buffer && !buffer->loading) {
                focus(pane.id);
                const auto *oldest = oldestHistoryMessage(*buffer);
                model.actions.push_back(
                    {"history", buffer->id, {}, oldest ? oldest->id : std::string{}});
            }
        });
        canvas->addChild(std::move(load));
        auto noMessages = std::make_unique<Label>();
        empty = noMessages.get();
        empty->setColor(colorSpecFromRole(ColorRole::OnSurfaceVariant));
        canvas->addChild(std::move(noMessages));
        auto typingFooter = std::make_unique<Node>();
        typing = typingFooter.get();
        auto reveal = std::make_unique<Node>();
        typingReveal = reveal.get();
        typing->addChild(std::move(reveal));
        auto paint = std::make_unique<Node>();
        typingPaint = paint.get();
        typingPaint->setHitTestVisible(false);
        typingReveal->addChild(std::move(paint));
        for (auto &avatar : typingAvatars) {
            avatar.background = rectangle(*typingPaint, 0, 0, 1, 1, {}, 0);
            avatar.initial =
                label(*typingPaint, "", 0, 0, 1, 12 * themeScale(), {}, themeMessageFont());
            avatar.initial->setHitTestVisible(false);
            auto image = std::make_unique<Image>();
            avatar.image = image.get();
            image->setFit(ImageFit::Contain);
            image->setHitTestVisible(false);
            typingPaint->addChild(std::move(image));
        }
        for (auto &name : typingNicks) {
            name = label(*typingPaint, "", 0, 0, 1, 12 * themeScale(), {}, themeMessageFont());
            name->setHitTestVisible(false);
        }
        typingPhrase = label(*typingPaint, "", 0, 0, 1, 12 * themeScale(),
                             themeForegroundColor("on_surface_variant"), themeMessageFont());
        typingPhrase->setHitTestVisible(false);
        auto overflow = std::make_unique<Button>();
        typingOverflow = overflow.get();
        overflow->setVariant(ButtonVariant::Ghost);
        overflow->inputArea()->setFocusOnPointerPress(false);
        overflow->inputArea()->setTabFocusKey("transcript:" + std::to_string(pane.id) +
                                              ":typing-overflow");
        overflow->setTooltip("Show everyone typing · Arrow keys scroll · Escape close");
        overflow->setOnClick([this] { toggleTypingList(); });
        typingReveal->addChild(std::move(overflow));
        for (auto &dot : typingDots)
            dot = rectangle(*typingPaint, 0, 0, 3 * themeScale(), 3 * themeScale(),
                            themeForegroundColor("on_surface_variant"), 2 * themeScale());
        canvas->addChild(std::move(typingFooter));
        auto list = std::make_unique<Node>();
        typingList = list.get();
        typingList->setZIndex(30);
        typingList->setVisible(false);
        auto dismiss = std::make_unique<InputArea>();
        typingDismiss = dismiss.get();
        dismiss->setFocusable(false);
        dismiss->setFocusOnPointerPress(false);
        dismiss->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT, BTN_RIGHT}));
        dismiss->setOnClick([this](const auto &) { closeTypingList(); });
        typingList->addChild(std::move(dismiss));
        typingListSurface =
            rectangle(*typingList, 0, 0, 1, 1, themeForegroundColor("surface_container_high"),
                      Style::radiusLg * themeScale());
        typingListTitle = label(*typingList, "Typing now", 0, 0, 1, 14 * themeScale(),
                                themeForegroundColor("on_surface"), themeMessageFont());
        typingListTitle->setHitTestVisible(false);
        auto listScroll = std::make_unique<ScrollView>();
        typingListScroll = listScroll.get();
        listScroll->setReserveScrollbarGutter(true);
        typingList->addChild(std::move(listScroll));
        preserveTypingFocus(*typingListScroll);
        chatLayer->addChild(std::move(list));
        auto jump = std::make_unique<Button>();
        unseen = jump.get();
        unseen->inputArea()->setFocusOnPointerPress(false);
        unseen->inputArea()->setTabFocusKey("transcript:" + std::to_string(pane.id) +
                                            ":follow-newest");
        unseen->setVariant(ButtonVariant::Primary);
        unseen->setGlyph("chevron-down");
        unseen->setTooltip("Jump to latest");
        unseen->setOnClick([this] {
            scrollToBoundary(true);
            focus(pane.id);
        });
        unseen->setZIndex(10);
        unseen->setVisible(false);
        chatLayer->addChild(std::move(jump));
    }
    ~Impl() {
        resetScrollbar();
        resetTypingMotion();
        for (auto &[id, retained] : caches)
            retireMedia(retained);
        for (auto &slot : slots)
            cancelEntrance(slot);
        closePopup();
        closeTypingList();
        alive.reset();
    }
    bool scrollbarHasCapture() const {
        for (Node *node = dispatcher ? dispatcher->capturedArea() : nullptr; node;
             node = node->parent())
            if (node == historyScrollbar)
                return true;
        return false;
    }
    void resetScrollbar() {
        scrollbarIdle.stop();
        if (auto *manager = view.animationManager())
            manager->cancel(scrollbarFade);
        scrollbarFade = 0;
        scrollbarCaptured = false;
        scrollbarActivity = false;
        if (historyScrollbar)
            historyScrollbar->setOpacity(0);
    }
    bool scrollbarCanShow() {
        return historyScrollbar && cache && active == pane.buffer && !switched && current() &&
               effectivelyVisible() && scroll->maxScrollOffset() > 1;
    }
    // Native scroll callbacks can run inside AnimationManager::tick(). Defer all
    // animation-list changes until the ordinary sync/layout pass.
    void revealScrollbar() { scrollbarActivity = true; }
    void armScrollbarIdle() {
        scrollbarIdle.stop();
        auto *manager = view.animationManager();
        if (!manager)
            return;
        manager->cancel(scrollbarFade);
        scrollbarFade = 0;
        historyScrollbar->setOpacity(1);
        // Capture release schedules a normal input frame; a stationary hold needs no timer.
        if (scrollbarCaptured)
            return;
        scrollbarIdle.start(std::chrono::milliseconds(600), [this] {
            if (!scrollbarCanShow() || scrollbarActivity)
                return;
            scrollbarCaptured = scrollbarHasCapture();
            if (scrollbarCaptured)
                return;
            auto *manager = view.animationManager();
            if (!manager || model.settings.reducedMotion || model.settings.fx == FxLevel::Off ||
                !MotionService::instance().enabled()) {
                historyScrollbar->setOpacity(0);
            } else {
                scrollbarFade = manager->animate(
                    1, 0, 150, Easing::EaseOutCubic,
                    [this](float value) { historyScrollbar->setOpacity(value); },
                    [this] { scrollbarFade = 0; }, &scrollbarFade);
                view.markPaintDirty();
            }
        });
    }
    void syncScrollbar() {
        if (!scrollbarCanShow()) {
            resetScrollbar();
            return;
        }
        const bool captured = scrollbarHasCapture();
        if (captured != scrollbarCaptured) {
            scrollbarCaptured = captured;
            revealScrollbar();
        }
        if (std::exchange(scrollbarActivity, false))
            armScrollbarIdle();
        if (scrollbarFade && (model.settings.reducedMotion || model.settings.fx == FxLevel::Off ||
                              !MotionService::instance().enabled())) {
            view.animationManager()->cancel(scrollbarFade);
            scrollbarFade = 0;
            historyScrollbar->setOpacity(0);
        }
    }
    void retireMedia(const Cache &retained) {
        if (mediaController)
            for (const auto &row : retained.rows)
                mediaController->bind(row.focusIdentity, "", false);
    }
    void retireDeletedMedia() {
        if (!mediaController)
            return;
        for (auto &[id, retained] : caches) {
            const auto found = model.buffers.find(id);
            if (found == model.buffers.end() ||
                retained.mediaParticipationRevision == found->second.participationRevision)
                continue;
            retained.mediaParticipationRevision = found->second.participationRevision;
            for (const auto &message : found->second.messages) {
                if (!message.deleted)
                    continue;
                size_t index = absent;
                if (const auto row = retained.ids.find(message.id);
                    row != retained.ids.end() && row->second < retained.rows.size() &&
                    retained.rows[row->second].id == message.id)
                    index = row->second;
                if (index == absent) {
                    const auto row = retained.keys.find(ui_logic::messageKey(message));
                    if (row != retained.keys.end())
                        index = row->second;
                }
                if (index < retained.rows.size())
                    mediaController->bind(retained.rows[index].focusIdentity, "", false);
            }
        }
    }
    Buffer *current() {
        const auto found = model.buffers.find(pane.buffer);
        return found == model.buffers.end() ? nullptr : &found->second;
    }
    const Buffer &presentationBuffer(const Buffer &buffer) const {
        if (buffer.kind != "search")
            return buffer;
        const auto valid = [&](const Buffer &source) {
            return source.server == buffer.server &&
                   (source.kind == "channel" || source.kind == "query");
        };
        if (const auto source = model.buffers.find(buffer.searchSource);
            source != model.buffers.end() && valid(source->second))
            return source->second;
        if (const auto source = model.mentionSources.find(buffer.searchSource);
            source != model.mentionSources.end() && valid(source->second))
            return source->second;
        return buffer;
    }
    static bool sourceCaptionVisible(const Buffer &buffer) {
        return buffer.kind == "mentions" || buffer.id == GlobalSearchBufferId ||
               buffer.id == BookmarksBufferId;
    }
    static const Message *sourceRecord(const Buffer &source, const std::string &id) {
        const auto indexed = source.sourceMessageIndex.find(id);
        if (indexed != source.sourceMessageIndex.end() &&
            indexed->second < source.messages.size() && source.messages[indexed->second].id == id)
            return &source.messages[indexed->second];
        const auto found = std::ranges::find(source.messages, id, &Message::id);
        return found == source.messages.end() ? nullptr : &*found;
    }
    const Message *sourceRecord(const Buffer *live, const std::string &buffer,
                                const std::string &id) const {
        if (live)
            if (const auto *message = sourceRecord(*live, id))
                return message;
        const auto retained = model.mentionSources.find(buffer);
        return retained == model.mentionSources.end() || &retained->second == live
                   ? nullptr
                   : sourceRecord(retained->second, id);
    }
    const Buffer *sourceContext(const Buffer &buffer, const Message &entry) const {
        const bool metadata = !entry.sourceBuffer.empty() || !entry.sourceId.empty() ||
                              !entry.sourceServer.empty() || !entry.sourceTarget.empty();
        const bool collection = buffer.id == GlobalSearchBufferId || buffer.id == BookmarksBufferId ||
                                !entry.reactionActor.empty();
        if ((buffer.kind == "search" || collection) && metadata) {
            const Buffer *source = nullptr;
            if (const auto live = model.buffers.find(entry.sourceBuffer);
                live != model.buffers.end())
                source = &live->second;
            else if (const auto retained = model.mentionSources.find(entry.sourceBuffer);
                     retained != model.mentionSources.end())
                source = &retained->second;
            if (!source || (source->kind != "channel" && source->kind != "query") ||
                source->server != entry.sourceServer || source->target != entry.sourceTarget)
                return nullptr;
            if (!entry.sourceId.empty())
                if (const auto *original = sourceRecord(source, source->id, entry.sourceId);
                    original && (original->deleted ||
                                 !sourceBodyVisible(model, *source, original->nick, original->own)))
                    return nullptr;
            if (collection && (!sourceBodyVisible(model, *source, entry.nick, entry.own) ||
                               isFool(model, source->server, entry.reactionActor) ||
                               (buffer.kind == "mentions" && !entry.own &&
                                isFool(model, source->server, entry.nick))))
                return nullptr;
            return source;
        }
        if (buffer.kind == "mentions") {
            const auto *source = resolveMessageSource(model, buffer, entry);
            return source && !isFool(model, source->server, entry.nick) ? source : nullptr;
        }
        return metadata || buffer.kind == "search" ? nullptr : &buffer;
    }
    FoolDisplay foolPolicy(const Buffer &buffer, const Message &entry) const {
        const auto *source = sourceContext(buffer, entry);
        return source ? effectiveFoolDisplay(model, *source, entry.nick, entry.own)
                      : FoolDisplay::Hidden;
    }
    FoolDisplay projectionPolicy(const Buffer &buffer, const Message &entry,
                                 const Buffer *source) const {
        if (!source || (entry.presence && entry.own && entry.activity == ActivityKind::Join))
            return FoolDisplay::Hidden;
        const auto policy = effectiveFoolDisplay(model, *source, entry.nick, entry.own);
        return aggregate(buffer) && policy != FoolDisplay::Shown && policy != FoolDisplay::Dimmed
                   ? FoolDisplay::Hidden
                   : policy;
    }
    bool foolish(const Buffer &buffer, const Message &entry) const {
        const auto *source = sourceContext(buffer, entry);
        return !source || (!entry.own && isFool(model, source->server, entry.nick));
    }
    bool friendAuthor(const Buffer &buffer, const Message &entry) const {
        const auto *source = sourceContext(buffer, entry);
        return source && !entry.presence && !entry.deleted &&
               isFriend(model, source->server, entry.nick);
    }
    const std::string &sourceServer(const Buffer &buffer, const Message &entry) const {
        const auto *source = sourceContext(buffer, entry);
        return source ? source->server : buffer.server;
    }
    const Message *quotedMessage(const Buffer &buffer, const Message &entry) const {
        const auto *source = sourceContext(buffer, entry);
        if (!source || entry.reply.empty())
            return nullptr;
        if (source == &buffer) {
            const auto index = resolve(buffer, entry.reply);
            if (index < buffer.messages.size())
                return &buffer.messages[index];
            return sourceRecord(nullptr, buffer.id, entry.reply);
        }
        return sourceRecord(source, source->id, entry.reply);
    }
    bool quoteReadable(const Buffer &buffer, const Message &entry, const Message &quote) const {
        const auto *source = sourceContext(buffer, entry);
        if (!source || quote.deleted)
            return false;
        if (source == &buffer) {
            const auto display = effectiveFoolDisplay(model, *source, quote.nick, quote.own);
            if (display != FoolDisplay::Shown && display != FoolDisplay::Dimmed)
                return false;
            const auto index = resolve(buffer, quote.id);
            if (index < buffer.messages.size())
                return readable(buffer, index);
        }
        return sourceBodyVisible(model, *source, quote.nick, quote.own);
    }
    bool omitQuote(const Buffer &buffer, const Message &entry, const Message *quote) const {
        const auto *source = quote && !quote->own ? sourceContext(buffer, entry) : nullptr;
        return source && isAlwaysHiddenFool(model, source->server, quote->nick);
    }
    static bool aggregate(const Buffer &buffer) {
        return buffer.kind == "search" || buffer.kind == "mentions";
    }
    bool revealPolicyCurrent(const Buffer &buffer) const {
        return cache && !aggregate(buffer) &&
               cache->revealedFoolRules == model.settings.foolRules &&
               cache->revealedBufferFools == model.settings.bufferFools &&
               cache->revealedFoolDisplay == model.settings.foolDisplay &&
               cache->revealedFoolServer == buffer.server &&
               cache->revealedFoolTarget == buffer.target &&
               cache->revealedFoolMapping == foolCaseMapping(model, buffer.server);
    }
    bool unreadAuthor(const Buffer &buffer, const Message &entry) const {
        const auto *source = sourceContext(buffer, entry);
        return source && countsFoolUnread(model, *source, entry.nick);
    }
    std::string privacyPolicy(const Buffer &buffer) const {
        std::string result = std::to_string(int(model.settings.foolDisplay)) + ":" +
                             std::to_string(model.settings.foolUnread) + ":" + buffer.kind + ":" +
                             buffer.server + ":" + buffer.target;
        for (const auto &[id, shown] : model.settings.bufferFools)
            result += "|" + std::to_string(id.size()) + ":" + id + (shown ? "+" : "-");
        for (const auto &rule : model.settings.foolRules)
            result += "|" + std::to_string(rule.nick.size()) + ":" + rule.nick +
                      std::to_string(rule.server.size()) + ":" + rule.server +
                      (rule.display ? std::to_string(int(*rule.display)) : "-");
        for (const auto &[id, network] : model.networks) {
            result += "|" + id + ":" +
                      (model.settings.foolRules.empty() ? std::string{} : network.caseMapping) +
                      ":" + network.nick + ":" + network.state + ":" + network.clientTagDeny;
            for (const auto &cap : network.caps)
                result += "|" + cap;
        }
        if (aggregate(buffer)) {
            for (const auto &[id, source] : model.buffers)
                result += "|" + id + ":" + source.server + ":" + source.target + ":" + source.kind +
                          ":" + std::to_string(source.messagesRevision) + ":" +
                          std::to_string(source.participationRevision);
            for (const auto &[id, source] : model.mentionSources)
                result += "|" + id + ":" + source.server + ":" + source.target + ":" + source.kind +
                          ":" + std::to_string(source.messagesRevision) + ":" +
                          std::to_string(source.participationRevision);
        }
        return result;
    }
    void openOriginal(const std::string &bufferId, const std::string &key) {
        const auto found = model.buffers.find(bufferId);
        const auto *entry = message(bufferId, key);
        if (bufferId != active || pane.buffer != active || found == model.buffers.end() || !entry ||
            !cache || !cache->keys.contains(key) || !readable(found->second, cache->keys.at(key)))
            return;
        if (found->second.kind == "search" || !entry->reactionActor.empty()) {
            model.actions.push_back({"search-jump", bufferId, entry->id, {}});
            return;
        }
        const auto *source = sourceContext(found->second, *entry);
        if (source && found->second.kind == "mentions")
            model.actions.push_back({"source-jump", source->id, entry->sourceId, {}});
    }
    std::vector<const Message *> retainedMentions(const Buffer &buffer) const {
        std::vector<const Message *> result;
        const auto retained = model.mentionSources.find(buffer.id);
        if (buffer.kind == "mentions" || retained == model.mentionSources.end())
            return result;
        ui_logic::forEachUnreadMention(model, buffer, retained->second, [&](const Message &entry) {
            if (entry.deleted || entry.nick.empty() || foolish(buffer, entry))
                return true;
            result.push_back(&entry);
            return true;
        });
        return result;
    }
    size_t mentionPosition(const Buffer &buffer, const std::vector<const Message *> &mentions) {
        if (mentionCursorBuffer != buffer.id) {
            mentionCursorBuffer = buffer.id;
            mentionCursor.clear();
        }
        const auto selected = identityIndex(selectedIdentity, selectedIndexHint);
        if (selectedIdentity != mentionSelectionIdentity) {
            mentionSelectionIdentity = selectedIdentity;
            if (selected < buffer.messages.size() && buffer.messages[selected].mention &&
                readable(buffer, selected) && !foolish(buffer, buffer.messages[selected]))
                mentionCursor = buffer.messages[selected].id;
        }
        for (size_t i = 0; i < mentions.size(); ++i)
            if (mentions[i]->id == mentionCursor)
                return i;
        return mentions.size();
    }
    void navigateMention(int direction) {
        const auto *buffer = current();
        if (!buffer || pane.buffer != active)
            return;
        const auto mentions = retainedMentions(*buffer);
        if (mentions.empty())
            return;
        if (!direction) {
            model.actions.push_back({"read", buffer->id, {}, {}});
            return;
        }
        const auto position = mentionPosition(*buffer, mentions);
        if ((direction < 0 && position == 0) || (direction > 0 && position >= mentions.size() - 1))
            return;
        const auto next = direction < 0 ? position - 1 : position + 1;
        mentionCursor = mentions[next]->id;
        model.actions.push_back({"source-jump", buffer->id, mentionCursor, {}});
    }
    bool jumpToSourceMessage(std::string_view id) {
        auto *buffer = current();
        if (!buffer || buffer->kind == "mentions")
            return false;
        if (active != pane.buffer || !cache)
            sync();
        const auto entry = std::find_if(buffer->messages.begin(), buffer->messages.end(),
                                        [id](const Message &entry) { return entry.id == id; });
        if (entry == buffer->messages.end() || entry->deleted || !sourceContext(*buffer, *entry))
            return false;
        const auto policy = foolPolicy(*buffer, *entry);
        if (policy != FoolDisplay::Shown && policy != FoolDisplay::Dimmed)
            return false;
        cancelFocusReveal();
        if (cache) {
            cache->historyDemandActive = false;
            cache->historyDemandKeys.clear();
            ++cache->gapNavigation;
        }
        pane.following = false;
        mentionCursorBuffer = buffer->id;
        mentionCursor = entry->id;
        jumpTarget = entry->id;
        view.markLayoutDirty();
        return true;
    }
    bool readable(const Buffer &buffer, size_t index) const {
        if (index >= buffer.messages.size() || !cache || index >= cache->rows.size() ||
            cache->messagesRevision != buffer.messagesRevision ||
            cache->rows[index].id != buffer.messages[index].id || buffer.messages[index].deleted ||
            cache->rows[index].hiddenActivity ||
            (cache->rows[index].activitySummary && !cache->rows[index].activityExpanded))
            return false;
        const auto &entry = buffer.messages[index];
        const auto key = std::string_view(cache->rows[index].key);
        if (entry.own && !entry.history && !entry.label.empty()
                ? !key.starts_with("echo:") || key.substr(5) != entry.label
                : !key.starts_with("message:") || key.substr(8) != entry.id)
            return false;
        const auto policy = foolPolicy(buffer, entry);
        return policy == FoolDisplay::Shown || policy == FoolDisplay::Dimmed ||
               (policy != FoolDisplay::Hidden && cache->rows[index].foolOpen &&
                cache->rows[index].display == policy && revealPolicyCurrent(buffer));
    }
    bool concealedFool(const Buffer &buffer, size_t index) const {
        if (index >= buffer.messages.size())
            return false;
        const auto &entry = buffer.messages[index];
        if (entry.deleted || aggregate(buffer) || foolPolicy(buffer, entry) != FoolDisplay::Blurred)
            return false;
        // Access restrictions also cover summaries and tombstones, not just concealment.
        return !readable(buffer, index);
    }
    size_t identityIndex(uint64_t identity, size_t hint = absent) const {
        if (!cache || !identity)
            return absent;
        if (hint < cache->rows.size() && cache->rows[hint].focusIdentity == identity)
            return hint;
        const auto found =
            std::find_if(cache->rows.begin(), cache->rows.end(),
                         [identity](const Row &row) { return row.focusIdentity == identity; });
        return found == cache->rows.end() ? absent : size_t(found - cache->rows.begin());
    }
    bool readableIdentity(uint64_t identity) const {
        const auto buffer = model.buffers.find(active);
        return active == pane.buffer && buffer != model.buffers.end() &&
               readable(buffer->second, identityIndex(identity));
    }
    std::optional<OrderedTextRange> orderedTextRange() const {
        if (!selectedText || selectedText->buffer != active || !cache || pane.buffer != active)
            return std::nullopt;
        const auto buffer = model.buffers.find(active);
        if (buffer == model.buffers.end())
            return std::nullopt;
        size_t first = identityIndex(selectedText->anchor.identity, selectedText->anchor.hint);
        size_t last = identityIndex(selectedText->focus.identity, selectedText->focus.hint);
        if (first >= buffer->second.messages.size() || last >= buffer->second.messages.size() ||
            buffer->second.messages[first].deleted || buffer->second.messages[last].deleted ||
            cache->rows[first].key != ui_logic::messageKey(buffer->second.messages[first]) ||
            cache->rows[last].key != ui_logic::messageKey(buffer->second.messages[last]))
            return std::nullopt;
        auto begin = selectedText->anchor;
        auto end = selectedText->focus;
        if (first > last || (first == last && begin.byte > end.byte)) {
            std::swap(first, last);
            std::swap(begin, end);
        }
        return OrderedTextRange{first, last, begin, end};
    }
    void clearTextSelection() {
        const bool captured = textDrag.armed;
        textDrag = {};
        selectedText.reset();
        keyboardSelection = false;
        for (auto &slot : slots)
            for (auto *rect : slot.selectionRects)
                rect->setVisible(false);
        if (captured && dispatcher && dispatcher->pointerCaptured())
            dispatcher->cancelPointerCapture();
        view.markPaintDirty();
    }
    void ensureSelectionGeometry(Row &row, const Message &entry) {
        if (!selectionRenderer || row.selectionGeometryReady || !row.fragmentsReady)
            return;
        if (!row.selectionText)
            row.selectionText.emplace();
        const auto document = parseIrcFormatting(
            entry.deleted ? std::string_view("Message deleted") : entry.text,
            themeForegroundColor("on_surface"), themeSurfaceColor("surface_container"));
        row.selectionText->update(document.text);
        if (selectedText)
            for (auto *endpoint : {&selectedText->anchor, &selectedText->focus})
                if (endpoint->identity == row.focusIdentity)
                    endpoint->byte = row.selectionText->snap(
                        std::min(endpoint->byte, row.selectionText->text().size()));
        row.selectionGeometryReady = true;
    }
    void ensureFragmentSelection(Row &row, Fragment &fragment) {
        if (fragment.selectionReady || !selectionRenderer || !row.selectionText)
            return;
        fragment.selection.rebuild(*selectionRenderer, *row.selectionText, fragment.displayBegin,
                                   fragment.displayEnd, fragment.text, cache->geometry.font,
                                   fragment.font, 0, true);
        selectionScratch.reserve(fragment.displayEnd - fragment.displayBegin + 2);
        fragment.selectionReady = true;
    }
    struct GameRow {
        const Slot &slot;
        games::Point origin;
        Renderer &renderer;
        FurnaceGame mode;
        std::uint64_t messageId;
        std::size_t firstSupport;
        using Kind = games::SupportKind;

        // The row is placed by the native scroller. Ignore transient entrance transforms
        // on content itself; the nodes below it are all positioned by layout.
        LayoutRect bounds(const Node *node) const {
            LayoutRect box{origin.x, origin.y, node->width(), node->height()};
            for (; node != slot.content && node != slot.decorations; node = node->parent()) {
                box.x += node->x();
                box.y += node->y();
            }
            return box;
        }

        FurnaceRun ink(const TextNode &text, Color color, bool measure = true) const {
            const auto box = bounds(&text);
            FurnaceRun run{text.text(),
                           text.font(),
                           {box.x, box.y},
                           text.fontSize(),
                           color,
                           text.maxWidth(),
                           text.maxLines(),
                           text.textAlign(),
                           text.ellipsize(),
                           text.useMarkup(),
                           text.inkCenterY()};
            const auto m = renderer.measureText(text.text(), text.fontSize(), text.font(),
                                                text.maxWidth(), text.maxLines(), text.textAlign(),
                                                text.ellipsize(), text.useMarkup());
            run.capturedMetrics = m;
            if (measure) {
                const float baseline =
                    box.y +
                    (text.inkCenterY() ? *text.inkCenterY() - (m.inkTop + m.inkBottom) * .5f : 0);
                run.extent = {box.x + m.inkLeft, baseline + m.inkTop, m.inkRight - m.inkLeft,
                              m.inkBottom - m.inkTop};
            }
            for (auto *parent = text.parent(); parent != slot.content && parent != slot.decorations;
                 parent = parent->parent())
                if (parent->clipChildren()) {
                    run.clip = bounds(parent);
                    break;
                }
            return run;
        }

        void support(FurnaceSnapshot &scene, Kind kind, LayoutRect box,
                     const std::optional<LayoutRect> &clip = {}) const {
            if (mode != FurnaceGame::FuseClimb || kind == Kind::None)
                return;
            if (clip) {
                const auto x = std::max(box.x, clip->x), y = std::max(box.y, clip->y);
                box = {x, y, std::min(box.x + box.width, clip->x + clip->width) - x,
                       std::min(box.y + box.height, clip->y + clip->height) - y};
            }
            if (box.width <= 0 || box.height <= 0 || box.x >= scene.width ||
                box.x + box.width <= 0 || box.y < 0 || box.y >= scene.height)
                return;
            // Each physical piece, including each reaction, needs its own one-shot identity.
            const auto part = scene.supports.size() - firstSupport + 1;
            const auto id = messageId + part * 0x9e3779b97f4a7c15ULL;
            scene.supports.push_back(
                {{box.x, box.y, box.width, box.height}, std::max<std::uint64_t>(1, id), kind});
        }

        void fixedInk(FurnaceSnapshot &scene, const TextNode &text, Color color, Kind kind) const {
            auto run = ink(text, color);
            if (kind == Kind::Separator &&
                (run.extent.y + run.extent.height <= 0 || run.extent.y >= scene.height))
                return;
            if (color.a > 0)
                support(scene, kind, run.extent, run.clip);
            run.role = kind;
            scene.runs.push_back(std::move(run));
        }

        void labelInk(FurnaceSnapshot &scene, const Label *label, std::optional<Color> color = {},
                      Kind kind = Kind::None, std::optional<std::size_t> plate = {}) const {
            if (label && label->visible())
                for (const auto &child : label->children())
                    if (const auto *text = dynamic_cast<const TextNode *>(child.get());
                        text && text->visible()) {
                        const auto prior = scene.runs.size();
                        fixedInk(scene, *text, color.value_or(text->color()), kind);
                        if (scene.runs.size() != prior)
                            scene.runs.back().plate = plate;
                    }
        }
        struct Preview {
            FurnacePlate plate;
            std::uint64_t revision;
        };
        std::optional<Preview> preview(FurnaceSnapshot &scene, std::uint64_t identity) const {
            if (!slot.preview || !slot.preview->visible())
                return {};
            const auto cardBox = bounds(slot.preview);
            if (cardBox.y + cardBox.height <= 0 || cardBox.y >= scene.height)
                return {};
            const auto card =
                slot.preview->loadedPaint(FurnaceSnapshot::maxPreviewBytes - scene.previewBytes);
            if (!card)
                return {};
            const auto plate = bounds(card->backing);
            const auto image = bounds(card->image);
            auto inkBounds = image;
            if (!card->cover) {
                const auto &r = *card->still;
                const float fit = std::min(image.width / r.width, image.height / r.height);
                inkBounds.width = r.width * fit;
                inkBounds.height = r.height * fit;
                inkBounds.x += (image.width - inkBounds.width) * .5f;
                inkBounds.y += (image.height - inkBounds.height) * .5f;
            }
            scene.previewBytes += card->still->pixels.size();
            labelInk(scene, card->site, {}, Kind::Preview);
            labelInk(scene, card->caption, {}, Kind::Preview);
            return Preview{{plate, card->backing->style(),
                            FurnacePreview{identity, image, card->still, card->radius, card->cover},
                            inkBounds},
                           card->revision};
        }
        void chrome(FurnaceSnapshot &scene, const Row &row, const Message &entry, const Geometry &g,
                    bool quoteVisible, std::optional<LayoutRect> previewCoverage) const {
            const auto plate = [&](LayoutRect box, const RoundedRectStyle &style, Kind kind) {
                if (style.fill.a <= 0 && (style.borderWidth <= 0 || style.border.a <= 0))
                    return false;
                scene.plates.push_back({box, style, {}, {}, kind});
                if (kind == Kind::Bubble) {
                    scene.plates.back().collision = previewCoverage;
                    // The painted rim is a ledge, not a wall in front of the message.
                    box.x += style.radius.tl;
                    box.width -= style.radius.tl + style.radius.tr;
                    box.height = std::min(box.height, 2 * g.scale);
                }
                support(scene, kind, box);
                return true;
            };
            if (slot.material->visible()) {
                const auto box = bounds(slot.material);
                RoundedRectStyle style{};
                style.fill = themeSurfaceFill(themeMessageBackground(entry.own, false, false));
                style.radius =
                    std::min({themeBubbleRadius() * .75f, box.width * .5f, box.height * .5f});
                style.border = withAlpha(themeColor("outline_variant"), .3f);
                style.borderWidth = g.scale;
                plate(box, style, Kind::Bubble);
            }
            if (slot.dense && slot.dense->visible()) {
                auto style = slot.dense->style();
                style.fill = denseBackground(entry, false);
                if (style.fill.a > 0) {
                    auto box = bounds(slot.material);
                    if (!g.bubbles && !entry.presence)
                        box.width = row.selectionWidth;
                    style.radius = std::min({g.cornerRadius, box.width * .5f, box.height * .5f});
                    plate(box, style, Kind::Bubble);
                }
            }
            std::optional<std::size_t> nickPlate, quotePlate;
            if (slot.nickChip && slot.nickChip->visible() &&
                plate(bounds(slot.nickChip), slot.nickChip->style(), Kind::Author))
                nickPlate = scene.plates.size() - 1;
            if (quoteVisible && slot.quoteCard && slot.quoteCard->visible()) {
                if (plate(bounds(slot.quoteCard), slot.quoteCard->style(), Kind::Quote))
                    quotePlate = scene.plates.size() - 1;
                if (slot.quoteRail && slot.quoteRail->visible() &&
                    plate(bounds(slot.quoteRail), slot.quoteRail->style(), Kind::None))
                    scene.plates.back().parent = quotePlate;
            }
            if (slot.avatarBackground && slot.avatarBackground->visible()) {
                const auto box = bounds(slot.avatarBackground);
                const auto &style = slot.avatarBackground->style();
                const bool ring = slot.avatarSprite && entry.own && !entry.action && g.channel &&
                                  !g.inlineChannel;
                FurnaceAvatar avatar{
                    box,
                    entry.nick,
                    slot.avatarColor,
                    style.radius.tl,
                    ring ? g.scale : 0,
                    themePairedForeground(scene.backdrop, themeForegroundColor("primary")),
                    messageId,
                    style};
                if (!slot.avatarSprite && slot.avatarInitial && slot.avatarInitial->visible())
                    avatar.initials = ink(*slot.avatarInitial, slot.avatarColor);
                if (slot.avatarSprite || avatar.initials)
                    scene.avatars.push_back(std::move(avatar));
                else
                    plate(box, style, Kind::Avatar);
            }
            labelInk(scene, slot.nickChipText, {},
                     mode == FurnaceGame::Breakout && !nickPlate ? Kind::Author : Kind::None,
                     nickPlate);
            Color authorInk = slot.avatarColor;
            for (const auto &[label, colors] : slot.labelInk) {
                const bool quote = label == slot.quoteAuthor || label == slot.quoteExcerpt;
                if (quote && !quoteVisible)
                    continue;
                if (label == slot.leadingNick)
                    authorInk = colors[0];
                const bool clock = g.dense() && !g.channel && label != slot.leadingNick &&
                                   row.showClock && label->text() == row.clockLabel;
                labelInk(scene, label, colors[0],
                         quote   ? Kind::None
                         : clock ? Kind::Clock
                                 : Kind::Author,
                         quote ? quotePlate : std::nullopt);
            }
            for (const auto &reaction : slot.reactions) {
                const auto *button = reaction.button;
                if (!button->visible())
                    continue;
                bool backed = false;
                for (const auto &child : button->children())
                    if (const auto *box = dynamic_cast<const RectNode *>(child.get());
                        box && box->visible())
                        backed |= plate(bounds(box), box->style(), Kind::Reaction);
                labelInk(scene, button->label(), button->foregroundColor(),
                         backed ? Kind::None : Kind::Reaction,
                         backed ? std::optional{scene.plates.size() - 1} : std::nullopt);
            }
            for (const auto *clock : {slot.channelTime, slot.bubbleTime})
                if (clock && clock->visible())
                    fixedInk(scene, *clock, row.metadataInk[0], Kind::Clock);

            if (mode == FurnaceGame::Aquarium)
                return;
            if (slot.mentionRail && slot.mentionRail->visible()) {
                plate(bounds(slot.mentionRail), slot.mentionRail->style(), Kind::None);
                labelInk(scene, slot.mentionMarker, {}, Kind::Separator);
            }
            const auto &check = slot.mark;
            if (entry.own && check.area && check.area->visible() && check.started < 0 &&
                check.status == entry.sendStatus &&
                (check.status == SendStatus::Sent || check.status == SendStatus::Confirmed)) {
                for (const auto *arm : {check.shortArm, check.longArm}) {
                    if (!arm->visible() || arm->opacity() <= 0)
                        continue;
                    auto style = arm->style();
                    style.fill = check.ink[0];
                    scene.marks.push_back({bounds(arm),
                                           style,
                                           arm->rotation(),
                                           {arm->transformOriginX(), arm->transformOriginY()}});
                }
            }
            const auto badge = [&](const Node *node, Color tint, FurnaceMark::Kind kind) {
                FurnaceMark mark{bounds(node), {}};
                mark.kind = kind;
                mark.style.fill = tint;
                for (auto *parent = node->parent(); parent != slot.content;
                     parent = parent->parent())
                    if (parent->clipChildren()) {
                        mark.clip = bounds(parent);
                        break;
                    }
                if (!slot.nickChip)
                    support(scene, Kind::Author, mark.bounds, mark.clip);
                scene.marks.push_back(mark);
            };
            if (slot.actionMarker && slot.actionMarker->visible() && slot.actionMarker->hasImage())
                badge(slot.actionMarker, authorInk, FurnaceMark::Kind::Action);
            if (slot.friendBadge && slot.friendBadge->visible()) {
                const auto tint = slot.nickChip ? slot.nickChipText->color()
                                  : g.bubbles && !entry.action
                                      ? themePairedForeground(row.backdrop[0], authorInk)
                                      : slot.avatarColor;
                badge(slot.friendBadge, tint, FurnaceMark::Kind::Friend);
            }
            if (!slot.decorations->visible())
                return;
            // The unread rule is paint only: a full-width platform would block the course.
            for (const auto &[rect, role] : slot.roleRects) {
                if (!rect->visible() || !rect->parent()->visible())
                    continue;
                const bool day = role == "surface_container_high";
                const auto box = bounds(rect);
                if (day) {
                    if (box.y + box.height <= 0 || box.y >= scene.height)
                        continue;
                    plate(box, rect->style(), Kind::Separator);
                } else if (box.y + box.height > 0 && box.y < scene.height)
                    scene.marks.push_back({box, rect->style()});
                for (const auto &child : rect->parent()->children())
                    if (const auto *label = dynamic_cast<const Label *>(child.get()))
                        labelInk(scene, label, {}, day ? Kind::None : Kind::Separator);
            }
        }
    };

    void captureJumpRow(FurnaceSnapshot &result, const Buffer &buffer, std::size_t index) {
        if (!readable(buffer, index))
            return;
        const auto &entry = buffer.messages[index];
        if (!furnaceMessageEligible(model, buffer, entry))
            return;
        const auto &g = cache->geometry;
        auto &renderer = *selectionRenderer;
        auto &row = cache->rows[index];
        const auto message = jumpMessageId(entry.id);
        const auto limit = result.jumpTiles.size() + 5;
        const auto tint = nickColor(model, entry.nick, sourceServer(buffer, entry));
        const auto fontSize = typedActivity(entry) ? g.activityFont : g.font;
        const bool monogram = model.settings.avatarStyle == "monogram" ||
                              model.settings.avatarStyle == "initials";
        result.sources.push_back(furnaceSource(entry, index));
        addJumpAuthor(result, renderer, message, entry.nick, tint, messagePrefixFont(true),
                      std::min(fontSize, 15 * result.scale.chat), monogram);
        const auto strip = [&](const MessageSelectionText &text, const Fragment &fragment,
                               Color color) {
            addJumpStrips(result, message,
                          FurnaceRun{fragment.text, fragment.font, {}, fontSize, color},
                          text, fragment.selection, fragment.displayBegin, fragment.displayEnd, limit);
        };
        if (row.fragmentsReady) {
            ensureSelectionGeometry(row, entry);
            if (!row.selectionText)
                return;
            for (auto &fragment : row.fragments) {
                if (result.jumpTiles.size() >= limit)
                    break;
                if (!fragment.url.empty() || fragment.displayEnd > row.selectionText->text().size())
                    continue;
                ensureFragmentSelection(row, fragment);
                if (fragment.selectionReady)
                    strip(*row.selectionText, fragment, fragment.color[0].value_or(row.bodyInk[0]));
            }
            return;
        }
        const auto backdrop = rowBackdrop(g, entry, false);
        const auto ink = themePairedForeground(backdrop, themeForegroundColor("on_surface"));
        auto doc = parseIrcFormatting(entry.text, ink, themeForegroundColor("surface_container"));
        if (entry.action)
            for (auto &run : doc.runs)
                run.style.italic = true;
        auto layout = wrap(renderer, doc, fontSize, activityBodyWidth(row, entry, g, cache->width),
                                 themeMessageFont(), typedActivity(entry) ? g.activityLine : g.bodyLine,
                                 model.settings.messageWrapColumns, model, buffer, entry.nick,
                                 entry.mentionNick, row.mentionHighlight, {backdrop, backdrop}, ink);
        MessageSelectionText text;
        text.update(doc.text);
        for (auto &fragment : layout.fragments) {
            if (result.jumpTiles.size() >= limit)
                break;
            if (!fragment.url.empty() || fragment.displayBegin >= fragment.displayEnd)
                continue;
            fragment.selection.rebuild(renderer, text, fragment.displayBegin, fragment.displayEnd,
                                       fragment.text, fontSize, fragment.font, 0, true);
            strip(text, fragment, fragment.color[0].value_or(ink));
        }
    }

    FurnaceSnapshot gameSnapshot(const Buffer &buffer, FurnaceGame mode,
                                 const Slot *arrival = nullptr,
                                 std::optional<std::size_t> jumpArrival = {}) {
        FurnaceSnapshot result;
        const auto viewport = viewportBounds();
        if (!viewport || !cache || pane.buffer != buffer.id || !selectionRenderer)
            return result;
        const auto &g = cache->geometry;
        result.scale = g.furnaceScale();
        result.rasterDensity = selectionRenderer->renderScale();
        result.width = scroll->width();
        const auto header = FurnaceSurface::barHeight(result.width, mode, result.scale.ui);
        result.height = scroll->height() - header;
        if (!result.playable())
            return result;
        result.presentation = g.presentation();
        result.backdrop = themeConversationBackdrop();
        if (mode == FurnaceGame::FuseJump) {
            if (jumpArrival) {
                captureJumpRow(result, buffer, *jumpArrival);
                return result;
            }
            std::vector<std::size_t> visibleRows;
            for (const auto &slot : slots) {
                if (!slot.area->visible() || !slot.body || slot.buffer != buffer.id ||
                    !readable(buffer, slot.index))
                    continue;
                float left, top, right, bottom;
                Node::transformedBounds(slot.area, left, top, right, bottom);
                if (right > viewport->x && left < viewport->x + viewport->width &&
                    bottom > viewport->y && top < viewport->y + viewport->height)
                    visibleRows.push_back(slot.index);
            }
            std::ranges::sort(visibleRows, std::greater<>());
            for (const auto index : visibleRows) {
                captureJumpRow(result, buffer, index);
                if (result.sources.size() == 24)
                    break;
            }
            return result;
        }
        std::size_t remaining = 2048;
        const auto addSource = [&](FurnaceSource source) {
            const auto prior = std::ranges::find(result.sources, source.id, &FurnaceSource::id);
            if (prior == result.sources.end())
                result.sources.push_back(std::move(source));
            else if (source.previewRevision)
                prior->previewRevision = source.previewRevision;
        };
        const auto candidates =
            arrival ? std::span<const Slot>(arrival, 1) : std::span<const Slot>(slots);
        for (const auto &slot : candidates) {
            if (result.sources.size() >= 64 || result.words.size() >= 256 || !remaining)
                break;
            const auto index = slot.index;
            if (!slot.area->visible() || !slot.body || slot.buffer != buffer.id ||
                !readable(buffer, index))
                continue;
            const auto &message = buffer.messages[index];
            auto &row = cache->rows[index];
            if (!furnaceMessageEligible(model, buffer, message) || !row.fragmentsReady ||
                row.focusIdentity != slot.focusIdentity || slot.revision != row.revision)
                continue;
            float left, top, right, bottom;
            Node::transformedBounds(slot.area, left, top, right, bottom);
            if (right <= viewport->x || left >= viewport->x + viewport->width ||
                bottom <= viewport->y || top >= viewport->y + viewport->height)
                continue;
            const auto identity = std::max<std::uint64_t>(1, std::hash<std::string>{}(message.id));
            GameRow placed{slot, {}, *selectionRenderer, mode, identity, result.supports.size()};
            Node::mapFromScene(scroll, left, top, placed.origin.x, placed.origin.y);
            placed.origin.y -= header;
            if (placed.origin.y + slot.area->height() <= 0)
                continue;
            const auto before = result.runs.size(), plateCount = result.plates.size(),
                       avatarCount = result.avatars.size(), markCount = result.marks.size();
            const auto pieces = std::min(slot.text.size(), row.fragments.size());
            for (size_t i = 0; i < pieces && remaining && result.words.size() < 256; ++i) {
                auto &fragment = row.fragments[i];
                const auto &piece = slot.text[i];
                const auto *text = piece.node;
                if (!text->visible() || fragment.displayBegin >= fragment.displayEnd)
                    continue;
                const auto line = placed.bounds(text->parent());
                if (line.y + line.height <= 0 || line.y >= result.height ||
                    line.x + line.width <= 0 || line.x >= result.width)
                    continue;
                const auto color = piece.color[0].value_or(row.bodyInk[0]);
                if (!fragment.nick.empty() ||
                    (mode == FurnaceGame::Aquarium && !fragment.url.empty())) {
                    placed.fixedInk(result, *text, color, GameRow::Kind::Author);
                    continue;
                }
                ensureSelectionGeometry(row, message);
                if (!row.selectionText || fragment.displayEnd > row.selectionText->text().size())
                    continue;
                const auto &selection = *row.selectionText;
                const auto body = selection.text();
                const auto &boundaries = selection.boundaries();
                ensureFragmentSelection(row, fragment);
                if (!fragment.selectionReady)
                    continue;
                const auto &metrics = fragment.selection.metrics();
                const auto baseline = placed.bounds(text);
                const float x = baseline.x - metrics.alignOffsetX;
                const float y = baseline.y - metrics.layoutBaseline;
                const auto first = result.words.size();
                // An IRC style boundary may bisect a native cluster. Use the full body's
                // legal UTF-8 endpoints, and the shaped fragment's visual (possibly RTL) cells.
                auto point = std::ranges::lower_bound(
                    boundaries,
                    selection.snap(fragment.displayBegin, MessageSelectionSnap::Before));
                const auto stop = std::ranges::lower_bound(
                    boundaries, selection.snap(fragment.displayEnd, MessageSelectionSnap::After));
                const auto space = [&](size_t byte) {
                    return g_unichar_isspace(g_utf8_get_char(body.data() + byte));
                };
                while (point < stop && remaining && result.words.size() < 256) {
                    if (space(*point)) {
                        ++point;
                        continue;
                    }
                    const auto begin = *point;
                    games::Word word;
                    word.message = identity;
                    word.id = std::max(begin, fragment.displayBegin);
                    while (point < stop && !space(*point) && remaining) {
                        fragment.selection.rectangles(*point, *(point + 1), gameCells);
                        for (const auto &cell : gameCells) {
                            const games::Rect box{x + cell.x, y + cell.y, cell.width, cell.height};
                            if (box.width <= .5f || box.x + box.width <= 0 ||
                                box.x >= result.width || box.y + box.height <= 0 ||
                                box.y >= result.height)
                                continue;
                            word.graphemes.push_back({box, *point - begin, *(point + 1) - begin});
                            if (!--remaining)
                                break;
                        }
                        ++point;
                    }
                    if (!word.graphemes.empty()) {
                        if (mode != FurnaceGame::Breakout)
                            word.text = body.substr(begin, *point - begin);
                        result.wordRuns.push_back(result.runs.size());
                        result.words.push_back(std::move(word));
                    }
                }
                if (first != result.words.size()) {
                    auto run = placed.ink(*text, color, false);
                    const auto &initial = result.words[first].graphemes.front().bounds;
                    float x0 = initial.x, y0 = initial.y, x1 = x0 + initial.width,
                          y1 = y0 + initial.height;
                    for (std::size_t w = first; w < result.words.size(); ++w)
                        for (const auto &cell : result.words[w].graphemes) {
                            const auto &b = cell.bounds;
                            x0 = std::min(x0, b.x);
                            x1 = std::max(x1, b.x + b.width);
                            y0 = std::min(y0, b.y);
                            y1 = std::max(y1, b.y + b.height);
                        }
                    run.extent = {x0, y0, x1 - x0, y1 - y0};
                    result.runs.push_back(std::move(run));
                }
            }
            std::size_t quote = absent;
            if (!arrival && slot.quoteAuthor)
                if (const auto *parent = quotedMessage(buffer, message);
                    parent && quoteReadable(buffer, message, *parent)) {
                    const auto i = resolve(buffer, parent->id);
                    if (i < buffer.messages.size() && parent == &buffer.messages[i] &&
                        readable(buffer, i) && furnaceMessageEligible(model, buffer, *parent))
                        quote = i;
                }
            auto preview = placed.preview(result, identity);
            placed.chrome(result, row, message, g, quote != absent,
                          preview ? preview->plate.collision : std::nullopt);
            if (preview)
                result.plates.push_back(std::move(preview->plate));
            if (result.runs.size() != before || result.plates.size() != plateCount ||
                result.avatars.size() != avatarCount || result.marks.size() != markCount) {
                auto source = furnaceSource(message, index);
                source.previewRevision = preview ? preview->revision : 0;
                addSource(std::move(source));
                if (quote != absent)
                    addSource(furnaceSource(buffer.messages[quote], quote));
            }
        }
        return result;
    }

    void setGameTranscript(bool playing) {
        if (playing && mentionHost)
            mentionHost->setMentions({});
        chatLayer->setOpacity(playing ? 0.f : 1.f);
        chatLayer->setHitTestVisible(!playing);
        chatLayer->setExcludeSubtreeFromTabOrder(playing);
    }
    void armFurnacePreview(std::optional<ArrivalClock::time_point> deadline) {
        if (furnaceDeadline == deadline)
            return;
        furnaceDeadline = deadline;
        if (!deadline) {
            furnacePreviewWait.stop();
            return;
        }
        furnacePreviewWait.start(
            std::max(std::chrono::milliseconds(1),
                     std::chrono::ceil<std::chrono::milliseconds>(*deadline - ArrivalClock::now())),
            [this] {
                furnaceDeadline.reset();
                if (game && game->climbing() && active == pane.buffer)
                    view.markLayoutDirty();
            });
    }
    void cancelFurnaceArrivals() {
        armFurnacePreview({});
        if (cache)
            cache->furnaceArrivals.clear();
    }
    void createGame() {
        auto surface = std::make_unique<FurnaceSurface>([this](bool restore) {
            cancelFurnaceArrivals();
            setGameTranscript(false);
            gameHud->setVisible(false);
            gameLeave(restore);
        });
        game = static_cast<FurnaceSurface *>(view.addChild(std::move(surface)));
    }
    void updateGame(Renderer &renderer, const Buffer &buffer) {
        if (!game && gamePresent && gameBank->retains(buffer.id))
            createGame();
        if (game && gamePresent && buffer.kind == "channel" && !buffer.archived) {
            const bool wasPlaying = game->playing();
            const auto &geometry = cache->geometry;
            game->setPosition(scroll->x(), scroll->y());
            game->setSize(scroll->width(), scroll->height());
            const auto scale = geometry.furnaceScale();
            if (game->jumping() &&
                (scroll->width() < 180 * scale.ui || scroll->height() < 130 * scale.chat)) {
                game->setSuspended(true);
                game->layout(renderer);
                return;
            }
            const auto restart =
                wasPlaying
                    ? game->restageIfChanged(geometry.presentation(), geometry.furnaceScale(),
                                             renderer)
                    : game->restoreOrRestage(*gameBank, model, buffer, geometry.presentation(),
                                             geometry.furnaceScale(), gameHud, renderer);
            if (restart) {
                cancelFurnaceArrivals();
                auto snapshot = gameSnapshot(buffer, *restart);
                if (snapshot.playable())
                    game->open(*gameBank, model, buffer, *restart, std::move(snapshot), gameHud,
                               &renderer);
                else
                    game->pause(wasPlaying);
            }
            if (game->playing() && (!wasPlaying || restart)) {
                setGameTranscript(true);
                view.setReadEligible(false);
                gameHud->setVisible(game->actionGame());
                pane.focusComposer = false;
                if (dispatcher && gameWindowActive)
                    dispatcher->setFocus(game->inputArea());
            }
            game->setSuspended(!gameWindowActive);
        }
        if (!game || !game->playing()) {
            if (furnaceDeadline)
                cancelFurnaceArrivals();
            return;
        }
        if ((game->climbing() || game->jumping()) && !cache->furnaceArrivals.empty()) {
            const auto now = ArrivalClock::now();
            std::optional<ArrivalClock::time_point> deadline;
            std::erase_if(cache->furnaceArrivals, [&](const FurnaceArrival &pending) {
                const auto &[identity, hint, expiry] = pending;
                const auto index = identityIndex(identity, hint);
                if (index >= buffer.messages.size())
                    return true;
                const auto &message = buffer.messages[index];
                if (!message.liveChat || message.history || message.own ||
                    message.arrival <= game->started() ||
                    !furnaceMessageEligible(model, buffer, message))
                    return true;
                if (game->jumping()) {
                    auto incoming = gameSnapshot(buffer, FurnaceGame::FuseJump, nullptr, index);
                    game->considerLive(buffer, std::move(incoming));
                    return true;
                }
                const auto slot = std::ranges::find_if(slots, [&](const Slot &item) {
                    return item.index == index && item.buffer == buffer.id && item.area->visible();
                });
                if (slot == slots.end())
                    return true;
                if (expiry > now && mediaController && mediaController->pending(identity)) {
                    deadline = deadline ? std::min(*deadline, expiry) : expiry;
                    return false;
                }
                auto incoming = gameSnapshot(buffer, FurnaceGame::FuseClimb, &*slot);
                if (!incoming.words.empty() || incoming.previewBytes || !incoming.supports.empty())
                    game->considerLive(buffer, std::move(incoming));
                return true;
            });
            armFurnacePreview(deadline);
        }
        game->layout(renderer);
    }
    std::optional<LayoutRect> viewportBounds() const {
        if (!view.visible() || view.width() <= 0 || view.height() <= 0)
            return std::nullopt;
        float left, top, right, bottom;
        Node::transformedBounds(scroll, left, top, right, bottom);
        for (const Node *node = &view; node; node = node->parent()) {
            if (!node->visible())
                return std::nullopt;
            if (node->clipChildren()) {
                float l, t, r, b;
                Node::transformedBounds(node, l, t, r, b);
                left = std::max(left, l);
                top = std::max(top, t);
                right = std::min(right, r);
                bottom = std::min(bottom, b);
            }
        }
        if (right <= left || bottom <= top)
            return std::nullopt;
        return LayoutRect{left, top, right - left, bottom - top};
    }
    bool cancelAutoscroll() { return std::exchange(autoscrolling, false); }
    bool beginAutoscroll(float x, float y) {
        auto bounds = viewportBounds();
        if (bounds && typing->visible() && typingExpansion > 0) {
            float left, top, right, bottom;
            Node::transformedBounds(typingReveal, left, top, right, bottom);
            bounds->height = std::max(0.f, std::min(bounds->y + bounds->height, top) - bounds->y);
        }
        if (!cache || active != pane.buffer || !windowActive || popupOwned || !bounds ||
            x < bounds->x || x >= bounds->x + bounds->width || y < bounds->y ||
            y >= bounds->y + bounds->height)
            return false;
        if (dispatcher)
            dispatcher->cancelPointerCapture();
        cancelFocusReveal();
        navigationRevealIdentity = 0;
        textDrag = {};
        autoscrolling = true;
        autoscrollAnchor = autoscrollPointer = y;
        autoscrollTime = model.now;
        // Stop native wheel inertia before this interaction owns the viewport.
        scroll->setScrollOffset(scroll->scrollOffset());
        return true;
    }
    void tickAutoscroll() {
        if (!autoscrolling)
            return;
        if (!cache || active != pane.buffer || !windowActive || popupOwned ||
            !effectivelyVisible() || !viewportBounds()) {
            cancelAutoscroll();
            return;
        }
        const float elapsed = float(std::clamp(model.now - autoscrollTime, 0., .05));
        autoscrollTime = model.now;
        const float distance = (autoscrollPointer - autoscrollAnchor) / themeScale();
        const float speed = std::clamp(std::abs(distance) - 8.f, 0.f, 240.f) * 8.f;
        if (speed > 0 && elapsed > 0) {
            scroll->setScrollOffset(scroll->scrollOffset() +
                                    std::copysign(speed * themeScale() * elapsed, distance));
        }
    }
    std::optional<TextEndpoint> textHit(float sceneX, float sceneY, bool insideOnly,
                                        uint64_t onlyIdentity = 0) {
        auto *buffer = current();
        if (!buffer || !cache || !selectionRenderer)
            return std::nullopt;
        const auto viewport = viewportBounds();
        if (!viewport)
            return std::nullopt;
        const float right = viewport->x + viewport->width;
        const float bottom = viewport->y + viewport->height;
        if (insideOnly &&
            (sceneX < viewport->x || sceneX >= right || sceneY < viewport->y || sceneY >= bottom))
            return std::nullopt;
        // Keep textDrag's original pointer for autoscroll; clamp only this endpoint query.
        if (!insideOnly) {
            sceneX = std::clamp(sceneX, viewport->x, std::nextafter(right, viewport->x));
            sceneY = std::clamp(sceneY, viewport->y, std::nextafter(bottom, viewport->y));
        }
        Slot *nearest = nullptr;
        float best = std::numeric_limits<float>::infinity();
        float hitX = 0, hitY = 0;
        for (auto &slot : slots) {
            if (!slot.area->visible() || slot.buffer != active ||
                slot.index >= buffer->messages.size() || slot.index >= cache->rows.size() ||
                (onlyIdentity && slot.focusIdentity != onlyIdentity))
                continue;
            const auto &entry = buffer->messages[slot.index];
            const auto &row = cache->rows[slot.index];
            if (!readable(*buffer, slot.index) || (entry.presence && buffer->kind != "search") ||
                entry.deleted || row.lines.empty() || !row.fragmentsReady ||
                slot.focusIdentity != row.focusIdentity)
                continue;
            float bodyLeft = std::numeric_limits<float>::infinity();
            float bodyTop = bodyLeft;
            float bodyRight = -bodyLeft, bodyBottom = -bodyLeft;
            for (const auto &[localX, localY] :
                 {std::pair{slot.bodyX, row.bodyOffset},
                  std::pair{slot.bodyX + row.contentWidth, row.bodyOffset},
                  std::pair{slot.bodyX, row.bodyOffset + row.bodyHeight},
                  std::pair{slot.bodyX + row.contentWidth, row.bodyOffset + row.bodyHeight}}) {
                float x, y;
                Node::mapToScene(slot.content, localX, localY, x, y);
                bodyLeft = std::min(bodyLeft, x);
                bodyTop = std::min(bodyTop, y);
                bodyRight = std::max(bodyRight, x);
                bodyBottom = std::max(bodyBottom, y);
            }
            if (bodyRight <= viewport->x || bodyLeft >= right || bodyBottom <= viewport->y ||
                bodyTop >= bottom)
                continue;
            float x, y;
            // The return value is containment, not inversion success; drag endpoints may be
            // outside.
            Node::mapFromScene(slot.content, sceneX, sceneY, x, y);
            const float dy =
                std::max({row.bodyOffset - y, y - row.bodyOffset - row.bodyHeight, 0.f});
            const bool inside = dy == 0 && x >= slot.bodyX && x <= slot.bodyX + row.contentWidth;
            if (insideOnly && !inside)
                continue;
            if (dy < best) {
                best = dy;
                nearest = &slot;
                hitX = x;
                hitY = y;
            }
        }
        if (!nearest)
            return std::nullopt;
        auto &row = cache->rows[nearest->index];
        ensureSelectionGeometry(row, buffer->messages[nearest->index]);
        if (!row.selectionGeometryReady)
            return std::nullopt;
        const float lineY = hitY - row.bodyOffset;
        const VisualLine *line = &row.lines.back();
        for (const auto &candidate : row.lines)
            if (lineY < candidate.top + candidate.height) {
                line = &candidate;
                break;
            }
        if (line->firstFragment == line->endFragment)
            return TextEndpoint{row.focusIdentity, row.selectionText->snap(line->displayBegin),
                                nearest->index};
        size_t chosen = absent;
        best = std::numeric_limits<float>::infinity();
        for (size_t i = line->firstFragment;
             i < line->endFragment && i < row.fragments.size() && i < nearest->text.size(); ++i) {
            const auto *area = nearest->text[i].node->parent();
            const float dx = std::max({area->x() - (hitX - nearest->bodyX),
                                       hitX - nearest->bodyX - area->x() - area->width(), 0.f});
            if (dx < best) {
                best = dx;
                chosen = i;
            }
        }
        if (chosen == absent)
            return std::nullopt;
        auto &fragment = row.fragments[chosen];
        ensureFragmentSelection(row, fragment);
        const auto *text = nearest->text[chosen].node;
        const auto *area = text->parent();
        const auto &metrics = fragment.selection.metrics();
        const float scale = selectionRenderer->renderScale();
        const float localX = hitX - nearest->bodyX - area->x() - text->x() + metrics.alignOffsetX;
        const float localY = hitY - row.bodyOffset - area->y() - text->y() +
                             std::floor(metrics.layoutBaseline * scale) / scale;
        size_t byte = fragment.selection.hit(localX, localY);
        const auto logical = row.selectionText->text();
        if (chosen + 1 == line->endFragment && fragment.displayEnd < line->displayEnd &&
            line->displayEnd <= logical.size()) {
            const auto gap =
                logical.substr(fragment.displayEnd, line->displayEnd - fragment.displayEnd);
            const auto end =
                row.selectionText->snap(fragment.displayEnd, MessageSelectionSnap::After);
            if (byte <= end &&
                std::all_of(gap.begin(), gap.end(), [](char c) { return c == ' '; })) {
                // Native unpainted suffixes share the logical trailing caret, including bidi
                // controls.
                fragment.selection.rectangles(byte, end, selectionScratch);
                if (selectionScratch.empty())
                    byte = row.selectionText->snap(line->displayEnd, MessageSelectionSnap::After);
            }
        }
        return TextEndpoint{row.focusIdentity, byte, nearest->index};
    }
    bool beginTextSelection(const Slot &slot, const InputArea::PointerData &pointer,
                            const InputArea &receiver) {
        if (pointer.button != BTN_LEFT || !pointer.pressed)
            return false;
        float sceneX, sceneY;
        Node::mapToScene(&receiver, pointer.localX, pointer.localY, sceneX, sceneY);
        const auto hit = textHit(sceneX, sceneY, true, slot.focusIdentity);
        if (!hit)
            return false;
        slot.area->setCursorShape(cursorText);
        cancelFocusReveal();
        navigationRevealIdentity = 0;
        for (auto &entry : slots)
            for (auto *rect : entry.selectionRects)
                rect->setVisible(false);
        keyboardSelection = false;
        textDrag = {};
        textDrag.armed = true;
        textDrag.owner = slot.focusIdentity;
        textDrag.pressX = textDrag.x = sceneX;
        textDrag.pressY = textDrag.y = sceneY;
        textDrag.lastScroll = model.now;
        selectedText = TextRange{active, *hit, *hit};
        selectedIdentity = slot.focusIdentity;
        selectedIndexHint = slot.index;
        if (dispatcher) {
            const auto *focused = dispatcher->focusedArea();
            if (!focused || focused->tabFocusKey() != composerFocusKey) {
                pane.focusComposer = false;
                dispatcher->setFocus(keys);
            }
        }
        view.markPaintDirty();
        return true;
    }
    void moveTextSelection(float x, float y) {
        if (!textDrag.armed || !selectedText)
            return;
        textDrag.x = x;
        textDrag.y = y;
        if (!textDrag.active && std::max(std::abs(x - textDrag.pressX),
                                         std::abs(y - textDrag.pressY)) > 4 * themeScale())
            textDrag.active = true;
        if (!textDrag.active)
            return;
        if (const auto hit = textHit(x, y, false))
            selectedText->focus = *hit;
        view.markLayoutDirty();
    }
    void moveTextSelection(const InputArea &receiver, const InputArea::PointerData &pointer) {
        float sceneX, sceneY;
        Node::mapToScene(&receiver, pointer.localX, pointer.localY, sceneX, sceneY);
        moveTextSelection(sceneX, sceneY);
    }
    void finishTextSelection(uint64_t identity) {
        if (textDrag.armed && textDrag.owner == identity) {
            textDrag.suppressedClick = textDrag.active ? identity : 0;
            textDrag.armed = textDrag.active = false;
            textDrag.owner = 0;
            for (auto &slot : slots)
                if (slot.focusIdentity == identity)
                    slot.area->setCursorShape(cursorArrow);
            view.markPaintDirty();
        }
    }
    bool consumeSelectionClick(uint64_t identity) {
        if (textDrag.suppressedClick != identity)
            return false;
        textDrag.suppressedClick = 0;
        return true;
    }
    void cancelTextDrag(uint64_t identity) {
        if (textDrag.armed && textDrag.owner == identity) {
            textDrag.armed = false;
            clearTextSelection();
        }
    }
    void tickTextSelection() {
        if (!textDrag.armed || !textDrag.active || !cache)
            return;
        const double elapsed = std::clamp(model.now - textDrag.lastScroll, 0., .05);
        textDrag.lastScroll = model.now;
        if (!elapsed)
            return;
        const auto viewport = viewportBounds();
        if (!viewport)
            return;
        const float top = viewport->y, bottom = viewport->y + viewport->height;
        const float edge = std::min((bottom - top) * .25f, 24 * themeScale());
        if (edge <= 0)
            return;
        float direction = 0;
        if (textDrag.y < top + edge)
            direction = -std::clamp((top + edge - textDrag.y) / edge, 0.f, 1.f);
        else if (textDrag.y > bottom - edge)
            direction = std::clamp((textDrag.y - bottom + edge) / edge, 0.f, 1.f);
        if (direction != 0) {
            const float previous = scroll->scrollOffset();
            const bool wasArranging = arranging;
            arranging = true;
            scroll->setScrollOffset(scroll->scrollOffset() +
                                    direction * 320 * themeScale() * float(elapsed));
            if (scroll->scrollOffset() != previous)
                revealScrollbar();
            arranging = wasArranging;
            pane.following = false;
            view.markLayoutDirty();
        }
    }
    void paintTextSelection(Slot &slot, const std::optional<OrderedTextRange> &selected,
                            float sceneTop, float sceneBottom, bool hovered) {
        size_t used = 0;
        if (selected && selectionRenderer && slot.index >= selected->first &&
            slot.index <= selected->last && slot.index < cache->rows.size()) {
            auto &row = cache->rows[slot.index];
            const auto &entry = model.buffers.at(active).messages[slot.index];
            if (readable(model.buffers.at(active), slot.index) &&
                (!entry.presence || model.buffers.at(active).kind == "search") && !entry.deleted) {
                ensureSelectionGeometry(row, entry);
                if (row.selectionText && row.selectionGeometryReady) {
                    const size_t begin = row.selectionText->snap(
                        std::min(slot.index == selected->first ? selected->begin.byte : 0,
                                 row.selectionText->text().size()),
                        MessageSelectionSnap::Before);
                    const size_t end = row.selectionText->snap(
                        std::min(slot.index == selected->last ? selected->end.byte
                                                              : row.selectionText->text().size(),
                                 row.selectionText->text().size()),
                        MessageSelectionSnap::After);
                    const float scale = selectionRenderer->renderScale();
                    float unused, clipTop, clipBottom;
                    // Viewport corners intentionally lie outside individual message rows.
                    Node::mapFromScene(slot.body, 0, sceneTop, unused, clipTop);
                    Node::mapFromScene(slot.body, 0, sceneBottom, unused, clipBottom);
                    if (clipBottom < clipTop)
                        std::swap(clipTop, clipBottom);
                    const auto plate = themeSelectionPlate(
                        row.backdrop[hovered], withAlpha(themeForegroundColor("primary"), .24f));
                    for (size_t i = 0; i < row.fragments.size() && i < slot.text.size(); ++i) {
                        auto &fragment = row.fragments[i];
                        const auto *text = slot.text[i].node;
                        const auto *area = text->parent();
                        if (area->y() + area->height() < clipTop || area->y() > clipBottom)
                            continue;
                        ensureFragmentSelection(row, fragment);
                        fragment.selection.rectangles(begin, end, selectionScratch);
                        if (selectionScratch.empty())
                            continue;
                        const auto &selectedText = fragment.selectionMarkup.empty()
                                                       ? fragment.text
                                                       : fragment.selectionMarkup;
                        const auto selectedInk = themePairedForeground(
                            plate, slot.text[i].color[hovered].value_or(row.bodyInk[hovered]));
                        const auto &metrics = fragment.selection.metrics();
                        for (const auto &cell : selectionScratch) {
                            if (used == slot.selectionRects.size()) {
                                auto *rect = rectangle(*slot.body, 0, 0, 1, 1, {}, 0);
                                rect->setZIndex(3);
                                rect->setClipChildren(true);
                                auto ink = std::make_unique<TextNode>();
                                ink->setUseMarkup(true);
                                ink->setMaxLines(1);
                                ink->setHitTestVisible(false);
                                rect->addChild(std::move(ink));
                                addRowPaint(*slot.body, slot.body->removeChild(rect));
                                slot.selectionRects.push_back(rect);
                            }
                            auto *rect = slot.selectionRects[used++];
                            rect->setPosition(
                                area->x() + text->x() - metrics.alignOffsetX + cell.x,
                                area->y() + text->y() -
                                    std::floor(metrics.layoutBaseline * scale) / scale + cell.y);
                            rect->setSize(cell.width, cell.height);
                            auto style = rect->style();
                            style.fill = plate;
                            rect->setStyle(style);
                            auto &ink = static_cast<TextNode &>(*rect->children().front());
                            if (ink.text() != selectedText)
                                ink.setText(selectedText);
                            if (ink.fontFamily() != text->fontFamily())
                                ink.setFontFamily(text->fontFamily());
                            if (ink.fontFeatures() != text->fontFeatures())
                                ink.setFontFeatures(text->fontFeatures());
                            ink.setFontSize(text->fontSize());
                            ink.setFontWeight(text->fontWeight());
                            ink.setSize(text->width(), text->height());
                            ink.setPosition(area->x() + text->x() - rect->x(),
                                            area->y() + text->y() - rect->y());
                            ink.setColor(selectedInk);
                            rect->setVisible(true);
                        }
                    }
                }
            }
        }
        for (; used < slot.selectionRects.size(); ++used)
            slot.selectionRects[used]->setVisible(false);
    }
    bool copySelection() {
        const auto selected = orderedTextRange();
        if (!selected ||
            (selected->first == selected->last && selected->begin.byte == selected->end.byte))
            return false;
        const auto &buffer = model.buffers.at(active);
        std::string output;
        bool first = true;
        for (size_t i = selected->first; i <= selected->last; ++i) {
            const auto &entry = buffer.messages[i];
            if (!readable(buffer, i) || (entry.presence && buffer.kind != "search") ||
                entry.deleted)
                continue;
            auto document = parseIrcFormatting(entry.text, themeForegroundColor("on_surface"),
                                               themeSurfaceColor("surface_container"));
            size_t begin = i == selected->first ? selected->begin.byte : 0;
            size_t end = i == selected->last ? selected->end.byte : document.text.size();
            if (i == selected->first || i == selected->last) {
                MessageSelectionText logical;
                logical.update(document.text);
                begin = logical.snap(std::min(begin, document.text.size()),
                                     MessageSelectionSnap::Before);
                end =
                    logical.snap(std::min(end, document.text.size()), MessageSelectionSnap::After);
            }
            if (!first)
                output += '\n';
            output.append(document.text, begin, end - begin);
            first = false;
        }
        if (first || output.empty())
            return false;
        clipboard.setClipboardText(output);
        return true;
    }
    size_t targetIndex(const TranscriptMessageTarget &target) const {
        if (!cache || target.buffer != active || pane.buffer != active)
            return absent;
        const auto buffer = model.buffers.find(active);
        if (buffer == model.buffers.end())
            return absent;
        const size_t index = identityIndex(
            target.identity, target.identity == selectedIdentity ? selectedIndexHint : absent);
        if (index >= buffer->second.messages.size() || index >= cache->rows.size())
            return absent;
        const auto &entry = buffer->second.messages[index];
        return readable(buffer->second, index) &&
                       (!entry.presence || buffer->second.kind == "search") &&
                       cache->rows[index].key == ui_logic::messageKey(entry)
                   ? index
                   : absent;
    }
    std::optional<TranscriptMessageTarget>
    resolveMessage(const TranscriptMessageTarget &target) const {
        const size_t index = targetIndex(target);
        if (index == absent)
            return std::nullopt;
        const auto &buffer = model.buffers.at(active);
        const auto &entry = buffer.messages[index];
        TranscriptMessageTarget resolved{};
        resolved.buffer = active;
        resolved.identity = cache->rows[index].focusIdentity;
        resolved.nick = entry.nick;
        resolved.canReply = quotable(buffer, entry);
        resolved.canReact = reactionPickerAllowed(model, buffer, entry);
        const auto slot = std::find_if(slots.begin(), slots.end(), [&](const Slot &candidate) {
            return candidate.buffer == active && candidate.focusIdentity == resolved.identity &&
                   candidate.area->visible();
        });
        if (slot != slots.end()) {
            float left, top, right, bottom, viewLeft, viewTop, viewRight, viewBottom;
            Node::transformedBounds(slot->material, left, top, right, bottom);
            Node::transformedBounds(scroll, viewLeft, viewTop, viewRight, viewBottom);
            left = std::max(left, viewLeft);
            top = std::max(top, viewTop);
            right = std::min(right, viewRight);
            bottom = std::min(bottom, viewBottom);
            if (right > left && bottom > top)
                resolved.anchor = LayoutRect{left, top, right - left, bottom - top};
        }
        return resolved;
    }
    std::optional<TranscriptMessageTarget> selectedMessage() const {
        if (sourceJumpIdentity && effectivelyVisible()) {
            TranscriptMessageTarget target{};
            target.buffer = active;
            target.identity = sourceJumpIdentity;
            return resolveMessage(target);
        }
        if (!nativeFocus(view))
            return std::nullopt;
        TranscriptMessageTarget target{};
        target.buffer = active;
        if (keys->focused())
            target.identity = selectedIdentity;
        else
            for (const auto &slot : slots)
                if (slot.buffer == active && slot.area->visible() && nativeFocus(*slot.area)) {
                    target.identity = slot.focusIdentity;
                    break;
                }
        return target.identity ? resolveMessage(target) : std::nullopt;
    }
    bool copySelectedMessage() {
        if (keyboardSelection)
            return false;
        const auto target = selectedMessage();
        const size_t index = target ? targetIndex(*target) : absent;
        if (index == absent || model.buffers.at(active).messages[index].deleted)
            return false;
        const auto &entry = model.buffers.at(active).messages[index];
        clipboard.setClipboardText(parseIrcFormatting(entry.text,
                                                      themeForegroundColor("on_surface"),
                                                      themeSurfaceColor("surface_container"))
                                       .text);
        return true;
    }
    bool textSelectionCommand(std::string_view command) {
        const auto target = selectedMessage();
        const size_t index = target ? targetIndex(*target) : absent;
        if (index == absent || model.buffers.at(active).messages[index].deleted) {
            clearTextSelection();
            return false;
        }
        if (command == "set-mark") {
            if (keyboardSelection && selectedText &&
                selectedText->focus.identity == target->identity)
                selectedText->anchor = selectedText->focus;
            else {
                clearTextSelection();
                const TextEndpoint endpoint{target->identity, 0, index};
                selectedText = TextRange{active, endpoint, endpoint};
                keyboardSelection = true;
            }
            view.markPaintDirty();
            return true;
        }
        if (!keyboardSelection || !selectedText ||
            selectedText->focus.identity != target->identity || !orderedTextRange()) {
            clearTextSelection();
            return false;
        }
        const auto &entry = model.buffers.at(active).messages[index];
        const auto document = parseIrcFormatting(entry.text, themeForegroundColor("on_surface"),
                                                 themeSurfaceColor("surface_container"));
        MessageSelectionText logical;
        logical.update(document.text);
        auto &byte = selectedText->focus.byte;
        byte = logical.snap(std::min(byte, document.text.size()), MessageSelectionSnap::Before);
        const auto &boundaries = logical.boundaries();
        if (command == "backward-char") {
            const auto it = std::lower_bound(boundaries.begin(), boundaries.end(), byte);
            if (it != boundaries.begin())
                byte = *std::prev(it);
        } else if (command == "forward-char") {
            const auto it = std::upper_bound(boundaries.begin(), boundaries.end(), byte);
            if (it != boundaries.end())
                byte = *it;
        } else if (command == "beginning-of-line") {
            const auto pos = byte ? document.text.rfind('\n', byte - 1) : std::string::npos;
            byte =
                logical.snap(pos == std::string::npos ? 0 : pos + 1, MessageSelectionSnap::After);
        } else if (command == "end-of-line") {
            const auto pos = document.text.find('\n', byte);
            byte = logical.snap(pos == std::string::npos ? document.text.size() : pos,
                                MessageSelectionSnap::Before);
        } else
            return false;
        view.markPaintDirty();
        return true;
    }
    bool navigateMessage(int delta) {
        auto *buffer = current();
        if (!buffer || !cache || active != pane.buffer || !effectivelyVisible())
            return false;
        cancelFocusReveal();
        view.clearTextSelection();
        jumpTarget.clear();
        const bool ownsKeyboard = nativeFocus(view);
        if (!ownsKeyboard) {
            selectedIdentity = 0;
            selectedIndexHint = absent;
        }
        if (!ownsKeyboard && (!dispatcher || !dispatcher->focusedArea()))
            return false;
        size_t index = ownsKeyboard && keys->focused()
                           ? identityIndex(selectedIdentity, selectedIndexHint)
                           : absent;
        if (ownsKeyboard && !keys->focused())
            for (const auto &slot : slots)
                if (slot.buffer == active && nativeFocus(*slot.area)) {
                    index = identityIndex(slot.focusIdentity, slot.index);
                    if (index < cache->rows.size() && index < buffer->messages.size() &&
                        readable(*buffer, index) && !buffer->messages[index].presence) {
                        selectedIdentity = cache->rows[index].focusIdentity;
                        selectedIndexHint = index;
                    } else {
                        selectedIdentity = 0;
                        selectedIndexHint = absent;
                    }
                    break;
                }
        if (ownsKeyboard && index == absent)
            return false;
        if (delta < 0) {
            if (index == absent)
                index = buffer->messages.size();
            do {
                if (!index) {
                    if (selectedIdentity) {
                        pane.focusComposer = false;
                        if (dispatcher)
                            dispatcher->setFocus(keys);
                        return true;
                    }
                    return false;
                }
                const size_t previous = index - 1;
                if (previous < cache->rows.size() && buffer->messages[previous].presence &&
                    cache->rows[previous].activityBegin != absent &&
                    cache->rows[previous].activityBegin < previous)
                    index = cache->rows[previous].activityBegin;
                else
                    index = previous;
            } while (!readable(*buffer, index) || buffer->messages[index].presence);
        } else if (delta > 0 && index != absent) {
            ++index;
            while (index < buffer->messages.size() &&
                   (!readable(*buffer, index) || buffer->messages[index].presence)) {
                if (index < cache->rows.size() && cache->rows[index].activityEnd != absent &&
                    cache->rows[index].activityEnd > index)
                    index = cache->rows[index].activityEnd;
                else
                    ++index;
            }
        } else
            index = absent;
        if (index >= buffer->messages.size() || index >= cache->rows.size()) {
            selectedIdentity = navigationRevealIdentity = 0;
            selectedIndexHint = absent;
            view.markLayoutDirty();
            return false;
        }
        selectedIdentity = cache->rows[index].focusIdentity;
        selectedIndexHint = index;
        navigationRevealIdentity = selectedIdentity;
        for (auto &slot : slots)
            if (slot.buffer == active && slot.focusIdentity == selectedIdentity)
                cancelEntrance(slot);
        pane.focusComposer = false;
        if (dispatcher)
            dispatcher->setFocus(keys);
        view.markLayoutDirty();
        return true;
    }
    bool replyToMessage(const TranscriptMessageTarget &target) {
        const size_t index = targetIndex(target);
        if (index == absent)
            return false;
        const auto &buffer = model.buffers.at(active);
        const auto &entry = buffer.messages[index];
        if (!quotable(buffer, entry))
            return false;
        reply(buffer.id, cache->rows[index].key);
        return true;
    }
    bool quoteToDraft(const TranscriptMessageTarget &target) {
        const size_t index = targetIndex(target);
        if (!onQuote || index == absent)
            return false;
        const auto &buffer = model.buffers.at(active);
        const auto &entry = buffer.messages[index];
        if ((buffer.kind != "channel" && buffer.kind != "query") || !quotable(buffer, entry))
            return false;
        const auto document = parseIrcFormatting(entry.text, themeForegroundColor("on_surface"),
                                                 themeSurfaceColor("surface_container"));
        if (!onQuote(buffer.id, document.text))
            return false;
        focus(pane.id);
        return true;
    }
    bool reactToMessage(const TranscriptMessageTarget &target, std::string emoji) {
        const size_t index = targetIndex(target);
        if (index == absent)
            return false;
        const auto &buffer = model.buffers.at(active);
        const auto &entry = buffer.messages[index];
        if (!referenceable(buffer, entry) || !reactionAllowed(model, buffer, entry, emoji))
            return false;
        react(buffer.id, cache->rows[index].key, std::move(emoji));
        return true;
    }
    const Message *message(std::string_view bufferId, std::string_view key) {
        const auto found = model.buffers.find(std::string(bufferId));
        if (found == model.buffers.end())
            return nullptr;
        const auto cached = caches.find(found->first);
        if (cached != caches.end()) {
            const auto index = cached->second.keys.find(std::string(key));
            if (index != cached->second.keys.end() &&
                index->second < found->second.messages.size() &&
                ui_logic::messageKey(found->second.messages[index->second]) == key)
                return &found->second.messages[index->second];
        }
        const auto row =
            std::find_if(found->second.messages.begin(), found->second.messages.end(),
                         [&](const auto &entry) { return ui_logic::messageKey(entry) == key; });
        return row == found->second.messages.end() ? nullptr : &*row;
    }
    bool scrollHalfPage(int direction) {
        if (!direction || !cache || active != pane.buffer || !current() || !effectivelyVisible() ||
            scroll->height() <= 0)
            return false;
        cancelAutoscroll();
        cancelFocusReveal();
        jumpTarget.clear();
        navigationRevealIdentity = 0;
        const float offset =
            std::clamp(scroll->scrollOffset() + scroll->height() * (direction < 0 ? -.5f : .5f),
                       0.f, scroll->maxScrollOffset());
        if (offset != scroll->scrollOffset())
            revealScrollbar();
        pane.following = scroll->maxScrollOffset() - offset <= 1;
        if (pane.following)
            pane.unseen = 0;
        cache->historyDemandActive = direction < 0;
        if (cache->historyDemandActive)
            cache->historyDemandKeys.clear();
        if (offset != scroll->scrollOffset())
            ++cache->gapNavigation;
        const bool wasArranging = std::exchange(arranging, true);
        scroll->setScrollOffset(offset);
        arranging = wasArranging;
        view.markLayoutDirty();
        return true;
    }
    bool scrollToBoundary(bool newest) {
        if (!cache || active != pane.buffer || !current() || !effectivelyVisible() ||
            scroll->height() <= 0)
            return false;
        cancelAutoscroll();
        if (scroll->scrollOffset() != (newest ? scroll->maxScrollOffset() : 0.f))
            revealScrollbar();
        cancelFocusReveal();
        scroll->cancelPendingScrollRequests();
        jumpTarget.clear();
        navigationRevealIdentity = 0;
        cache->historyDemandActive = false;
        cache->historyDemandKeys.clear();
        pane.following = newest;
        if (newest) {
            clearTextSelection();
            pane.unseen = 0;
        } else {
            const bool wasArranging = std::exchange(arranging, true);
            if (scroll->scrollOffset() != 0)
                ++cache->gapNavigation;
            scroll->setScrollOffset(0);
            arranging = wasArranging;
        }
        view.markLayoutDirty();
        return true;
    }
    static void preserveTypingFocus(Node &node) {
        if (auto *area = dynamic_cast<InputArea *>(&node)) {
            area->setFocusable(false);
            area->setTabStop(false);
            area->setFocusOnPointerPress(false);
        }
        for (const auto &child : node.children())
            preserveTypingFocus(*child);
    }
    void resetTypingMotion() {
        if (auto *manager = view.animationManager())
            manager->cancelForOwner(typing);
        typingAnimation = 0;
        typingExpansion = typingTarget = 0;
        typingGeometryReady = false;
        setTypingOverflowInteractive(false);
    }
    void syncTypingMotion(bool shown) {
        auto *manager = view.animationManager();
        const float target = shown && typingActive ? 1.f : 0.f;
        const float speed = MotionService::instance().speed();
        const bool speedChanged = typingAnimation && typingSpeed != speed;
        const bool snap = !shown || switched || !typingGeometryReady || !manager ||
                          model.settings.reducedMotion || model.settings.fx == FxLevel::Off ||
                          !MotionService::instance().enabled();
        if ((snap && (typingAnimation || typingExpansion != target)) || target != typingTarget ||
            speedChanged) {
            if (manager && typingAnimation)
                manager->cancel(typingAnimation);
            typingAnimation = 0;
            typingTarget = target;
            if (snap)
                typingExpansion = target;
            else
                typingAnimation = manager->animate(
                    typingExpansion, target,
                    speedChanged ? 200.f * std::abs(target - typingExpansion) : 200.f,
                    Easing::EaseOutCubic,
                    [this](float value) {
                        typingExpansion = value;
                        view.markLayoutDirty();
                    },
                    [this] {
                        typingAnimation = 0;
                        view.markLayoutDirty();
                    },
                    typing);
        }
        typingSpeed = speed;
        typingGeometryReady = shown;
    }
    void setTypingOverflowInteractive(bool interactive) {
        if (typingOverflowInteractive == interactive)
            return;
        typingOverflowInteractive = interactive;
        typingOverflow->setHitTestVisible(interactive);
        typingOverflow->setEnabled(interactive);
        typingOverflow->setExcludeSubtreeFromTabOrder(!interactive || typingRemaining == 0);
        if (interactive)
            return;
        closeTypingList();
        cancelMessagePresses(*typingOverflow);
        if (!dispatcher)
            return;
        for (Node *node = dispatcher->capturedArea(); node; node = node->parent())
            if (node == typingOverflow) {
                dispatcher->cancelPointerCapture();
                break;
            }
        for (Node *node = dispatcher->focusedArea(); node; node = node->parent())
            if (node == typingOverflow) {
                dispatcher->setFocus(nullptr);
                dispatcher->restoreTabFocus(
                    {.index = std::nullopt, .key = composerFocusKey, .fallbackKey = std::nullopt});
                break;
            }
    }
    void closeTypingList() {
        if (!typingListOpen)
            return;
        typingListOpen = false;
        cancelMessagePresses(*typingList);
        if (dispatcher)
            for (Node *node = dispatcher->capturedArea(); node; node = node->parent())
                if (node == typingList) {
                    dispatcher->cancelPointerCapture();
                    break;
                }
        typingList->setVisible(false);
        auto &content = *typingListScroll->content();
        while (!content.children().empty())
            content.removeChild(content.children().back().get());
        view.markLayoutDirty();
    }
    void toggleTypingList() {
        if (typingListOpen) {
            closeTypingList();
            return;
        }
        if (!typingOverflowInteractive || typingParticipants.empty() || active != pane.buffer)
            return;
        auto &content = *typingListScroll->content();
        while (!content.children().empty())
            content.removeChild(content.children().back().get());
        for (const auto &nick : typingParticipants) {
            auto row = std::make_unique<Flex>();
            row->setJustify(FlexJustify::Center);
            row->setAlign(FlexAlign::Start);
            row->setHitTestVisible(false);
            auto *name = label(*row, nick, 0, 0, 1, 14 * themeScale(),
                               nickTextColor(model, nick, current()->server,
                                             themeForegroundColor("surface_container_high")),
                               themeMessageFont());
            name->setHitTestVisible(false);
            content.addChild(std::move(row));
        }
        typingListScroll->requestScrollToOffset(0);
        typingListOpen = true;
        typingList->setVisible(true);
        view.markLayoutDirty();
    }
    bool handleTypingKey(const InputArea::KeyData &key) {
        if (!key.pressed || key.preedit || !nativeFocus(view))
            return false;
        const int direction = emacsListStep(key.sym, key.modifiers);
        if (typingOverflow->inputArea()->focused() && typingListOpen &&
            (!key.modifiers || direction)) {
            const float step = 28 * themeScale();
            if (key.sym == XKB_KEY_Escape)
                closeTypingList();
            else if (key.sym == XKB_KEY_Up || direction < 0)
                typingListScroll->scrollBy(-step);
            else if (key.sym == XKB_KEY_Down || direction > 0)
                typingListScroll->scrollBy(step);
            else if (key.sym == XKB_KEY_Page_Up)
                typingListScroll->scrollBy(-typingListScroll->height());
            else if (key.sym == XKB_KEY_Page_Down)
                typingListScroll->scrollBy(typingListScroll->height());
            else if (key.sym == XKB_KEY_Home)
                typingListScroll->setScrollOffset(0);
            else if (key.sym == XKB_KEY_End)
                typingListScroll->setScrollOffset(typingListScroll->maxScrollOffset());
            else
                return false;
            view.markLayoutDirty();
            return true;
        }
        return false;
    }
    bool handleKey(const InputArea::KeyData &key) {
        if (!key.pressed || key.preedit || !nativeFocus(view))
            return false;
        if (handleTypingKey(key))
            return true;
        if (!key.modifiers && keys->focused() &&
            (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_KP_Enter)) {
            const auto *buffer = current();
            const auto index = identityIndex(selectedIdentity, selectedIndexHint);
            if (!buffer || active != pane.buffer || !readable(*buffer, index) ||
                buffer->messages[index].presence || buffer->messages[index].id.empty())
                return false;
            const auto slot = std::find_if(slots.begin(), slots.end(), [&](const Slot &entry) {
                return entry.buffer == active && entry.focusIdentity == selectedIdentity &&
                       entry.area->visible() && !entry.area->excludeSubtreeFromTabOrder();
            });
            if (slot != slots.end())
                messageLinks(*slot->area, *buffer, index);
            return true;
        }
        if (contextKey(key)) {
            if (dispatcher && dispatcher->focusedArea() &&
                dispatcher->focusedArea()->tabFocusKey().starts_with("blastirc.media.thumbnail."))
                return false;
            const auto slot = std::find_if(slots.begin(), slots.end(), [&](const Slot &entry) {
                return entry.buffer == active && !entry.area->excludeSubtreeFromTabOrder() &&
                       (nativeFocus(*entry.area) ||
                        (keys->focused() && entry.focusIdentity == selectedIdentity));
            });
            if (slot == slots.end())
                return false;
            menu(*slot->area, slot->buffer, slot->key);
            return true;
        }
        if (key.sym == XKB_KEY_Home) {
            if (scroll->scrollOffset() != 0)
                revealScrollbar();
            cancelFocusReveal();
            pane.following = false;
            scroll->setScrollOffset(0);
        } else if (key.sym == XKB_KEY_End) {
            if (scroll->scrollOffset() != scroll->maxScrollOffset())
                revealScrollbar();
            cancelFocusReveal();
            pane.following = true;
            pane.unseen = 0;
        } else
            return false;
        view.markLayoutDirty();
        return true;
    }
    void launch(std::string url, uint64_t identity, bool preview = true) {
        const auto *buffer = current();
        const auto index = identityIndex(identity);
        if (!buffer || !readable(*buffer, index) || !allowedUrl(url))
            return;
        const auto &server = sourceServer(*buffer, buffer->messages[index]);
        if (usesNetworkProxy(model, server)) {
            model.status = "Opening links is disabled for proxied networks. Copy the URL to "
                           "open it outside BlastIRC.";
            return;
        }
        if (preview && mediaController && !foolish(*buffer, buffer->messages[index]) &&
            mediaController->openUrl(url, identity, server))
            return;
        if (urlOpeners.size() >= 16) {
            model.status = "Too many URL open requests are still running.";
            return;
        }
        char executable[] = "xdg-open";
        char *arguments[] = {executable, url.data(), nullptr};
        pid_t process = -1;
        const int error = posix_spawnp(&process, executable, nullptr, nullptr, arguments, environ);
        if (!error)
            urlOpeners.push_back(process);
        else
            model.status = "Cannot open URL: xdg-open could not be started.";
    }
    size_t resolve(const Buffer &buffer, const std::string &id) const {
        const auto found = cache->ids.find(id);
        if (found != cache->ids.end()) {
            if (found->second == absent && cache->messagesRevision == buffer.messagesRevision &&
                cache->rows.size() == buffer.messages.size())
                return absent;
            if (found->second < buffer.messages.size() && buffer.messages[found->second].id == id)
                return found->second;
        }
        // Only an unseen/changed reference scans IDs, never text or wrapping.
        // Negative results survive until history changes or an echo supplies that ID.
        const auto message = std::find_if(buffer.messages.begin(), buffer.messages.end(),
                                          [&](const auto &entry) { return entry.id == id; });
        const size_t index =
            message == buffer.messages.end() ? absent : size_t(message - buffer.messages.begin());
        cache->ids[id] = index;
        return index;
    }
    void messageLinks(Node &anchor, const Buffer &buffer, size_t index) {
        const auto &entry = buffer.messages[index];
        const auto identity = cache->rows[index].focusIdentity;
        const auto *context = sourceContext(buffer, entry);
        const auto source =
            std::array{entry.id,       entry.nick,         entry.reply,        entry.sourceBuffer,
                       entry.sourceId, entry.sourceServer, entry.sourceTarget, buffer.kind,
                       context->id,    context->server,    context->target};
        const auto document = parseIrcFormatting(entry.text, themeForegroundColor("on_surface"),
                                                 themeSurfaceColor("surface_container"));
        std::vector<std::pair<std::string, std::function<void()>>> actions;
        std::vector<ContextMenuEntry> entries;
        for (const auto &link : detectLinks(document)) {
            if (std::any_of(actions.begin(), actions.end(),
                            [&](const auto &action) { return action.first == link.url; }))
                continue;
            actions.emplace_back(link.url, [this, bufferId = buffer.id, identity, source,
                                            text = entry.text, url = link.url] {
                const auto found = model.buffers.find(bufferId);
                const auto index = identityIndex(identity);
                if (bufferId != active || pane.buffer != bufferId || found == model.buffers.end() ||
                    !readable(found->second, index))
                    return;
                const auto &current = found->second.messages[index];
                const auto *context = sourceContext(found->second, current);
                if (current.text != text || current.presence ||
                    std::array{current.id, current.nick, current.reply, current.sourceBuffer,
                               current.sourceId, current.sourceServer, current.sourceTarget,
                               found->second.kind, context->id, context->server,
                               context->target} != source)
                    return;
                const auto document =
                    parseIrcFormatting(current.text, themeForegroundColor("on_surface"),
                                       themeSurfaceColor("surface_container"));
                const auto links = detectLinks(document);
                if (std::any_of(links.begin(), links.end(),
                                [&](const auto &link) { return link.url == url; }))
                    launch(url, identity);
            });
            ContextMenuEntry item;
            item.label = link.url;
            item.value = actions.size() - 1;
            entries.push_back(std::move(item));
        }
        popup(anchor, std::move(actions), std::move(entries), {});
    }
    void closePopup() {
        ++popupGeneration;
        if (!popupOwned)
            return;
        popupOwned = false;
        if (view.popupContext())
            view.popupContext()->closeSelectDropdown();
    }
    void popup(Node &anchor, std::vector<std::pair<std::string, std::function<void()>>> actions,
               std::vector<ContextMenuEntry> menu, std::optional<InputArea::PointerData> pointer) {
        if (actions.empty() || !view.popupContext())
            return;
        float left, top, right, bottom;
        Node::transformedBounds(&anchor, left, top, right, bottom);
        const auto viewport = viewportBounds();
        if (!viewport)
            return;
        const float viewLeft = viewport->x, viewTop = viewport->y;
        const float viewRight = viewLeft + viewport->width, viewBottom = viewTop + viewport->height;
        if (right <= viewLeft || left >= viewRight || bottom <= viewTop || top >= viewBottom)
            return;
        left = std::clamp(left, viewLeft, viewRight);
        top = std::clamp(top, viewTop, viewBottom);
        right = std::clamp(right, left, viewRight);
        bottom = std::clamp(bottom, top, viewBottom);
        SelectPopupContext::DropdownRequest request;
        request.inputSerial = pointer ? std::optional<uint32_t>(pointer->serial) : std::nullopt;
        request.pointerContextMenu = pointer.has_value();
        request.anchorX = int(std::floor(pointer ? pointer->sceneX : left));
        request.anchorY = int(std::floor(pointer ? pointer->sceneY : top));
        request.anchorWidth = pointer ? 1 : std::max(1, int(std::ceil(right - left)));
        request.anchorHeight = pointer ? 1 : std::max(1, int(std::ceil(bottom - top)));
        request.menuWidth = 240 * themeScale();
        request.maxMenuWidth = 420 * themeScale();
        request.fontSize = 14 * themeScale();
        request.font = themeUiFont();
        request.maxVisibleOptions = 12;
        request.menu = std::move(menu);
        std::weak_ptr<int> guard = alive;
        const auto generation = ++popupGeneration;
        const auto current = model.buffers.find(active);
        popupPolicy =
            current == model.buffers.end() ? std::string{} : privacyPolicy(current->second);
        popupOwned = true;
        view.popupContext()->openSelectDropdown(
            request, {
                         .onSelect =
                             [this, guard, generation, actions = std::move(actions)](size_t index) {
                                 if (guard.expired())
                                     return;
                                 const auto current = model.buffers.find(active);
                                 if (generation == popupGeneration && pane.buffer == active &&
                                     current != model.buffers.end() &&
                                     popupPolicy == privacyPolicy(current->second) &&
                                     index < actions.size()) {
                                     popupOwned = false;
                                     ++popupGeneration;
                                     actions[index].second();
                                 }
                             },
                         .onDismiss =
                             [this, guard, generation] {
                                 if (!guard.expired() && generation == popupGeneration)
                                     popupOwned = false;
                             },
                     });
    }
    void reply(const std::string &bufferId, const std::string &key) {
        const auto found = model.buffers.find(bufferId);
        const auto *entry = message(bufferId, key);
        if (pane.buffer != bufferId || found == model.buffers.end() || !entry || !cache ||
            !cache->keys.contains(key) || !readable(found->second, cache->keys.at(key)) ||
            !quotable(found->second, *entry))
            return;
        focus(pane.id);
        pane.reply = key;
        pane.focusComposer = true;
    }
    void react(const std::string &bufferId, const std::string &key, std::string emoji) {
        const auto found = model.buffers.find(bufferId);
        const auto *entry = message(bufferId, key);
        if (bufferId == active && pane.buffer == active && found != model.buffers.end() && entry &&
            cache && cache->keys.contains(key) && readable(found->second, cache->keys.at(key)) &&
            referenceable(found->second, *entry) &&
            reactionAllowed(model, found->second, *entry, emoji))
            model.actions.push_back({"react", bufferId, std::move(emoji), entry->id});
    }
    void menu(Node &anchor, const std::string &bufferId, const std::string &key,
              std::optional<InputArea::PointerData> pointer = {}) {
        const auto found = model.buffers.find(bufferId);
        const auto *entry = message(bufferId, key);
        if (bufferId != active || pane.buffer != active || found == model.buffers.end() || !entry ||
            !cache || !cache->keys.contains(key) || !readable(found->second, cache->keys.at(key)))
            return;
        std::vector<std::pair<std::string, std::function<void()>>> actions;
        std::vector<ContextMenuEntry> entries;
        auto actionEntry = [&](const char *icon) {
            ContextMenuEntry item;
            item.label = actions.back().first;
            item.icon = icon;
            item.value = actions.size() - 1;
            return item;
        };
        auto separate = [&] {
            if (!entries.back().separator)
                entries.emplace_back().separator = true;
        };
        std::optional<ContextMenuEntry> deletion;
        if (const auto *description = sendDescription(model, found->second, *entry);
            description && cache->geometry.conversation) {
            auto &heading = entries.emplace_back();
            heading.header = true;
            heading.label = description;
        }
        if (outboxFailure(*entry)) {
            if (entry->sendStatus == SendStatus::Failed) {
                actions.emplace_back("Retry send", [this, bufferId, id = entry->id] {
                    model.actions.push_back({"retry-send", bufferId, {}, id});
                });
                entries.push_back(actionEntry("refresh"));
            }
            actions.emplace_back("Delete local message", [this, bufferId, id = entry->id] {
                model.actions.push_back({"delete-send", bufferId, {}, id});
            });
            entries.push_back(actionEntry("trash"));
            separate();
        }
        actions.emplace_back("Copy text", [this, bufferId, key] {
            const auto found = model.buffers.find(bufferId);
            if (bufferId != active || pane.buffer != active || found == model.buffers.end() ||
                !cache || !cache->keys.contains(key) ||
                !readable(found->second, cache->keys.at(key)))
                return;
            if (const auto *entry = message(bufferId, key)) {
                const auto document =
                    parseIrcFormatting(entry->text, themeForegroundColor("on_surface"),
                                       themeSurfaceColor("surface_container"));
                clipboard.setClipboardText(document.text);
            }
        });
        entries.push_back(actionEntry("clipboard"));
        const auto *bookmarkSource = sourceContext(found->second, *entry);
        if (bookmarkSource && sourceBodyVisible(model, *bookmarkSource, entry->nick, entry->own) &&
            !entry->presence && !entry->deleted && !entry->pending && !entry->nick.empty() &&
            (entry->storageSequence || !entry->sourceId.empty())) {
            const bool remove = bufferId == BookmarksBufferId;
            actions.emplace_back(remove ? "Remove bookmark" : "Toggle bookmark",
                                 [this, bufferId, key, remove] {
                const auto found = model.buffers.find(bufferId);
                const auto *current = message(bufferId, key);
                if (bufferId == active && found != model.buffers.end() && current && cache &&
                    cache->keys.contains(key) && readable(found->second, cache->keys.at(key)))
                    model.actions.push_back({remove ? "remove-bookmark" : "bookmark",
                                             bufferId, current->id, {}});
            });
            entries.push_back(actionEntry("bookmark"));
        }
        separate();
        if (quotable(found->second, *entry)) {
            actions.emplace_back("Reply", [this, bufferId, key] { reply(bufferId, key); });
            entries.push_back(actionEntry("arrow-back-up"));
            if (onQuote && (found->second.kind == "channel" || found->second.kind == "query")) {
                const auto identity = cache->rows[cache->keys.at(key)].focusIdentity;
                actions.emplace_back("Quote into draft", [this, bufferId, identity] {
                    TranscriptMessageTarget target{};
                    target.buffer = bufferId;
                    target.identity = identity;
                    quoteToDraft(target);
                });
                entries.push_back(actionEntry("blockquote"));
            }
        }
        if (referenceable(found->second, *entry)) {
            ContextMenuEntry reactions;
            reactions.label = "React";
            reactions.icon = "mood-smile";
            for (const auto emoji : quickReactions)
                if (reactionAllowed(model, found->second, *entry, emoji)) {
                    const auto network = model.networks.find(found->second.server);
                    const bool own = network != model.networks.end() &&
                                     ownReaction(network->second, *entry, emoji);
                    actions.emplace_back(std::string(own ? "Remove " : "React ") +
                                             std::string(emoji),
                                         [this, bufferId, key, emoji = std::string(emoji)] {
                                             react(bufferId, key, emoji);
                                         });
                    auto item = actionEntry("mood-smile");
                    item.label = emoji;
                    item.checkmark = true;
                    item.toggleState = own ? 1 : 0;
                    reactions.children.push_back(std::move(item));
                }
            if (cache && bufferId == active) {
                const auto origin = cache->keys.find(key);
                if (origin != cache->keys.end() && origin->second < cache->rows.size() &&
                    reactionPickerAllowed(model, found->second, *entry)) {
                    const auto identity = cache->rows[origin->second].focusIdentity;
                    actions.emplace_back("Choose emoji…", [this, bufferId, identity] {
                        command("message-react:" + bufferId + "\n" + std::to_string(identity));
                    });
                    reactions.children.push_back(actionEntry("mood-smile"));
                }
            }
            if (!reactions.children.empty())
                entries.push_back(std::move(reactions));
            if (entry->own && capability(model, found->second, "message-tags") &&
                (capability(model, found->second, "draft/message-redaction") ||
                 capability(model, found->second, "draft/message-redaction-0.1"))) {
                actions.emplace_back("Delete message", [this, bufferId, key] {
                    const auto found = model.buffers.find(bufferId);
                    const auto *entry = message(bufferId, key);
                    if (found != model.buffers.end() && entry && entry->own && cache &&
                        cache->keys.contains(key) && readable(found->second, cache->keys.at(key)) &&
                        referenceable(found->second, *entry) &&
                        capability(model, found->second, "message-tags") &&
                        (capability(model, found->second, "draft/message-redaction") ||
                         capability(model, found->second, "draft/message-redaction-0.1")))
                        model.actions.push_back({"redact", bufferId, {}, entry->id});
                });
                deletion = actionEntry("trash");
            }
        }
        separate();
        const auto index = cache->keys.at(key);
        const auto identity = cache->rows[index].focusIdentity;
        const auto url = cache->rows[index].previewUrl;
        if (mediaController && !entry->presence && !foolish(found->second, *entry) &&
            mediaController->canLoadPreview(identity, url)) {
            const auto *context = sourceContext(found->second, *entry);
            const auto source = std::array{
                entry->id,       entry->nick,         entry->reply,        entry->sourceBuffer,
                entry->sourceId, entry->sourceServer, entry->sourceTarget, found->second.kind,
                context->id,     context->server,     context->target};
            actions.emplace_back("Load preview", [this, bufferId, identity, source,
                                                  text = entry->text, url] {
                const auto found = model.buffers.find(bufferId);
                const auto index = identityIndex(identity);
                if (bufferId != active || pane.buffer != bufferId || found == model.buffers.end() ||
                    !readable(found->second, index) || !mediaController)
                    return;
                const auto &entry = found->second.messages[index];
                const auto *context = sourceContext(found->second, entry);
                if (entry.text != text || entry.presence || foolish(found->second, entry) ||
                    std::array{entry.id, entry.nick, entry.reply, entry.sourceBuffer,
                               entry.sourceId, entry.sourceServer, entry.sourceTarget,
                               found->second.kind, context->id, context->server,
                               context->target} != source)
                    return;
                const auto document =
                    parseIrcFormatting(entry.text, themeForegroundColor("on_surface"),
                                       themeSurfaceColor("surface_container"));
                const auto links = detectLinks(document);
                if (!links.empty() && links.front().url == url)
                    mediaController->loadPreview(identity, url);
            });
            entries.push_back(actionEntry("download"));
        }
        if (found->second.kind == "mentions" || found->second.kind == "search") {
            actions.emplace_back("Open original",
                                 [this, bufferId, key] { openOriginal(bufferId, key); });
            entries.push_back(actionEntry("arrow-up-right"));
        }
        if (found->second.kind != "mentions" && !found->second.server.empty() &&
            !entry->nick.empty()) {
            const auto nick = entry->nick;
            actions.emplace_back("Whois " + nick, [this, bufferId, key, nick] {
                const auto *source = message(bufferId, key);
                const auto found = model.buffers.find(bufferId);
                if (source && source->nick == nick && found != model.buffers.end() && cache &&
                    cache->keys.contains(key) && readable(found->second, cache->keys.at(key)))
                    command("nick-action:" + bufferId + "\n" + nick + "\nwhois");
            });
            entries.push_back(actionEntry("user"));
        }
        if (deletion) {
            separate();
            entries.push_back(std::move(*deletion));
        }
        if (entries.back().separator)
            entries.pop_back();
        popup(anchor, std::move(actions), std::move(entries), pointer);
    }

    bool timestampVisible(const Row &row, const Buffer &buffer, size_t index) const {
        if (!model.settings.timestamps || row.hiddenActivity ||
            (row.activitySummary && !row.activityExpanded))
            return false;
        if (buffer.kind == "search")
            return true;
        const auto &g = cache->geometry;
        const bool byMinute = g.groupsByMinute();
        const auto separateActivityClock = [&](const Message &entry) {
            return g.bubbles ? entry.presence : byMinute && typedActivity(entry);
        };
        if ((g.bubbles && !byMinute) || separateActivityClock(buffer.messages[index]))
            return true;
        if (row.grouped && byMinute)
            return false;
        size_t previous = row.projected ? row.previousVisible : index ? index - 1 : absent;
        while (previous < cache->rows.size()) {
            const auto &prior = cache->rows[previous];
            if (!prior.hiddenActivity && (!prior.activitySummary || prior.activityExpanded) &&
                !separateActivityClock(buffer.messages[previous]))
                break;
            previous = prior.previousVisible;
        }
        if (previous >= buffer.messages.size())
            return true;
        const auto &entry = buffer.messages[index];
        const auto &prior = buffer.messages[previous];
        return row.day || ((entry.timestamp != prior.timestamp || !entry.timestamp) &&
                           displayMinute(entry) != displayMinute(prior));
    }
    void rowState(Row &row, const Buffer &buffer, size_t index) {
        const auto &entry = buffer.messages[index];
        if (!row.projected)
            row.unread = index == cache->divider;
        const bool folded = row.foolFold && !row.activityExpanded;
        row.presence = entry.presence && !folded;
        const size_t previous = row.projected ? row.previousVisible : index ? index - 1 : absent;
        row.day = previous == absent ||
                  (entry.timestamp != buffer.messages[previous].timestamp &&
                   displayDay(entry.timestamp) != displayDay(buffer.messages[previous].timestamp));
        const auto &g = cache->geometry;
        row.grouped = false;
        if (!folded && !aggregate(buffer) && previous < cache->rows.size() && row.gapHeight == 0 &&
            !row.day && !row.unread && !entry.presence && !entry.action && !entry.deleted) {
            const auto &prior = buffer.messages[previous];
            if (!prior.presence && !prior.action && !prior.deleted) {
                const bool byMinute = g.groupsByMinute();
                if (byMinute) {
                    const auto network = model.networks.find(buffer.server);
                    const std::string_view mapping =
                        network == model.networks.end() ? "rfc1459" : network->second.caseMapping;
                    const auto ordinary = [](const Row &candidate) {
                        return candidate.display == FoolDisplay::Shown ||
                               candidate.display == FoolDisplay::Dimmed || candidate.foolOpen;
                    };
                    row.grouped = !entry.nick.empty() && entry.own == prior.own &&
                                  sameNick(entry.nick, prior.nick, mapping) &&
                                  sameDisplayMinute(entry, prior) && ordinary(row) &&
                                  ordinary(cache->rows[previous]);
                } else {
                    row.grouped = !(g.channel && entry.own) &&
                                  (!cache->rows[previous].foolFold ||
                                   cache->rows[previous].activityExpanded) &&
                                  entry.nick == prior.nick && entry.timestamp >= prior.timestamp &&
                                  entry.timestamp - prior.timestamp < 300;
                }
                for (size_t i = previous + 1; row.grouped && i < index; ++i) {
                    const auto &skipped = buffer.messages[i];
                    row.grouped = (byMinute && typedActivity(skipped)) ||
                                  (cache->rows[i].display == FoolDisplay::Hidden && !skipped.own &&
                                   isAlwaysHiddenFool(model, buffer.server, skipped.nick));
                }
            }
        }
        row.showClock = timestampVisible(row, buffer, index);
        row.mentionHighlight = cache->geometry.conversation && entry.mention && !entry.own &&
                               !entry.presence && !entry.pending && !entry.deleted &&
                               !foolish(buffer, entry);
    }
    float activityBodyWidth(const Row &row, const Message &entry, const Geometry &g,
                            float width) const {
        const bool notice = typedActivity(entry);
        const bool collapsed = row.activitySummary && !row.activityExpanded;
        const float available =
            notice ? std::max(1.f, 2 * width - g.chatWidth - 2 * g.metrics.inset * g.scale) -
                         g.activityClockExtent(row.showClock && !collapsed)
                   : g.bodyWidth(width, entry.presence);
        return std::max(1.f, available - (notice ? 2 * g.activityPadding() : 0) -
                                 (row.activitySummary ? g.activityChevron() : 0));
    }
    void estimateHeight(Row &row, const Buffer &buffer, size_t index, const Geometry &g,
                        float width) {
        const auto &entry = buffer.messages[index];
        if (row.foolFold && !row.activityExpanded) {
            row.bodyHeight = g.activityLine;
            row.bodyOffset = (row.day ? g.day : 0) + (row.unread ? g.unread : 0) +
                             g.groupGap(false, false) + g.activityPaddingY();
            row.height = row.bodyOffset + row.bodyHeight + g.activityPaddingY() + g.rowGap(false) +
                         row.gapHeight;
            return;
        }
        const bool notice = typedActivity(entry);
        const bool collapsed = row.activitySummary && !row.activityExpanded;
        const float paddingY = notice ? g.activityPaddingY() : g.paddingY(entry.presence);
        row.prefixWidth = notice ? 0 : g.prefixWidth(entry.presence);
        float bodyWidth = activityBodyWidth(row, entry, g, width);
        if (!entry.presence && g.reading)
            bodyWidth = std::min(bodyWidth, g.proseWidth);
        const auto &text = collapsed ? row.activityLabel : entry.text;
        const float font = notice ? g.activityFont : g.font;
        const float line = notice ? g.activityLine : g.bodyLine;
        const float lines = std::max(1.f, std::ceil(float(text.size()) * font * .5f / bodyWidth));
        row.bodyHeight = line * lines;
        const float header = g.bubbles      ? g.nickHeader
                             : entry.action ? 0
                                            : g.metadataHeader + g.stackedHeaderGap();
        row.bodyOffset = paddingY + (row.day ? g.day : 0) + (row.unread ? g.unread : 0) +
                         g.groupGap(entry.presence, row.grouped) +
                         (!collapsed && g.authorHeader(row.grouped, entry.presence) ? header : 0) +
                         (entry.reply.empty() ? 0 : g.quote) +
                         (sourceCaptionVisible(buffer) ? g.metadataHeader : 0);
        const float footer = g.footerVisible(entry, row.showClock)
                                 ? g.footerExtent(entry, bodyWidth, row.showClock) + g.footerGap()
                                 : 0;
        row.height = row.bodyOffset + row.bodyHeight + footer + paddingY +
                     g.rowGap(entry.presence);
        if (!entry.reactions.empty())
            row.height += g.reaction;
        row.height += row.gapHeight;
    }
    Row estimate(const Buffer &buffer, size_t index, const Geometry &g, float width) {
        Row row;
        row.key = ui_logic::messageKey(buffer.messages[index]);
        row.id = buffer.messages[index].id;
        row.focusIdentity = nextFocusMessageIdentity++;
        rowState(row, buffer, index);
        estimateHeight(row, buffer, index, g, width);
        return row;
    }
    void extendSmartPresence(const Buffer &buffer, std::string_view mapping) {
        auto &c = *cache;
        const size_t processed = c.smartEligible.size();
        c.smartEligible.resize(buffer.messages.size());
        for (size_t i = processed; i < buffer.messages.size(); ++i) {
            const auto &entry = buffer.messages[i];
            const auto old = irc::casefold(entry.nick, mapping);
            auto &times = c.smartActivity[old];
            if (!entry.presence && !entry.deleted) {
                times.push_back(entry.timestamp);
                if (times.size() > 5)
                    times.pop_front();
            }
            size_t recent = 0;
            bool live = false;
            for (const auto at : times)
                if (at <= entry.timestamp) {
                    live = live || entry.timestamp - at <= 300;
                    recent += entry.timestamp - at <= 7 * 86400;
                }
            c.smartEligible[i] = entry.own || live || recent >= 5;
            if (entry.activity == ActivityKind::Nick && !entry.activityTarget.empty()) {
                const auto replacement = irc::casefold(entry.activityTarget, mapping);
                if (old != replacement) {
                    auto &destination = c.smartActivity[replacement];
                    destination.insert(destination.end(), times.begin(), times.end());
                    std::sort(destination.begin(), destination.end());
                    while (destination.size() > 5)
                        destination.pop_front();
                    c.smartActivity.erase(old);
                }
            }
        }
    }
    void projectActivities(const Buffer &buffer, const Geometry &g, float width, PresenceMode mode,
                           size_t first, bool reflow, size_t appendFrom) {
        auto &c = *cache;
        const auto &smartEligible = c.smartEligible;
        first = std::min(first, c.rows.size());
        if (first == c.rows.size()) {
            c.projectedPresence = mode;
            c.projectionFrom = absent;
            return;
        }
        size_t previous =
            first ? (c.rows[first].projected ? c.rows[first].previousVisible : first - 1) : absent;
        bool unreadPending = c.divider != absent && c.divider < first &&
                             (previous == absent || previous < c.divider);
        auto project = [&](size_t index, bool hidden, bool summary, bool expanded, size_t begin,
                           size_t end, std::string_view label,
                           FoolDisplay display = FoolDisplay::Shown) {
            auto &row = c.rows[index];
            const auto &entry = buffer.messages[index];
            const size_t oldPrevious = row.projected ? row.previousVisible
                                       : index       ? index - 1
                                                     : absent;
            const bool unread = index == c.divider || unreadPending;
            const bool muted = !entry.own && !unreadAuthor(buffer, entry);
            const bool fold = summary && display == FoolDisplay::Minimized;
            bool reshape =
                row.hiddenActivity != hidden || row.activitySummary != summary ||
                row.activityExpanded != expanded || row.activityLabel != label ||
                oldPrevious != previous || row.unread != (hidden || muted ? false : unread) ||
                row.display != display || row.foolFold != fold || (reflow && typedActivity(entry));
            const double oldHeight = row.height;
            const bool oldClock = row.showClock;
            const bool oldGroup = row.grouped, oldDay = row.day;
            if (row.display != display)
                row.foolOpen = false;
            row.display = display;
            row.foolFold = fold;
            row.hiddenActivity = hidden;
            row.activitySummary = summary;
            row.activityExpanded = expanded;
            row.activityBegin = begin;
            row.activityEnd = end;
            row.previousVisible = previous;
            row.projected = true;
            row.unread = hidden || muted ? false : unread;
            row.activityLabel = label;
            if (mediaController && (!readable(buffer, index) || foolish(buffer, entry)))
                mediaController->bind(row.focusIdentity, "", false);
            if (hidden) {
                row.day = row.grouped = false;
                unreadPending = unread;
                row.height = row.bodyHeight = row.bodyOffset = row.footerHeight = 0;
            } else {
                rowState(row, buffer, index);
                reshape = reshape || oldClock != row.showClock || oldGroup != row.grouped ||
                          oldDay != row.day;
                if (reshape)
                    estimateHeight(row, buffer, index, g, width);
                previous = index;
                unreadPending = muted ? unread : false;
            }
            if (reshape || hidden) {
                row.measured = false;
                row.fragmentsReady = false;
                row.fragments.clear();
                row.lines.clear();
                row.selectionText.reset();
                row.selectionGeometryReady = false;
                row.reactions.clear();
            }
            if (row.height != oldHeight)
                c.heights.add(index, row.height - oldHeight);
        };
        const auto hiddenByPresence = [&](size_t index) {
            const auto &entry = buffer.messages[index];
            return typedActivity(entry) && (mode == PresenceMode::Hidden ||
                                            (mode == PresenceMode::Smart && !smartEligible[index]));
        };
        for (size_t index = first; index < c.rows.size();) {
            const auto &entry = buffer.messages[index];
            const auto *source = sourceContext(buffer, entry);
            const auto policy = projectionPolicy(buffer, entry, source);
            if (policy == FoolDisplay::Hidden || policy == FoolDisplay::Blurred) {
                project(index, policy == FoolDisplay::Hidden, false,
                        policy == FoolDisplay::Blurred && c.rows[index].foolOpen, index, index + 1,
                        {}, policy);
                ++index;
                continue;
            }
            if (policy == FoolDisplay::Minimized) {
                const bool open = c.rows[index].display == policy && c.rows[index].foolOpen;
                const auto mapping = foolCaseMapping(model, source->server);
                const auto day = displayDay(entry.timestamp);
                size_t end = index + 1, count = 1;
                for (; end < c.rows.size() && end != c.divider; ++end) {
                    const auto &next = buffer.messages[end];
                    const auto *nextSource = sourceContext(buffer, next);
                    const auto nextPolicy = projectionPolicy(buffer, next, nextSource);
                    if (nextPolicy == FoolDisplay::Hidden ||
                        ((nextPolicy == FoolDisplay::Shown || nextPolicy == FoolDisplay::Dimmed) &&
                         hiddenByPresence(end)))
                        continue;
                    if (nextPolicy != policy || nextSource != source ||
                        !sameNick(entry.nick, next.nick, mapping) ||
                        displayDay(next.timestamp) != day ||
                        open != (c.rows[end].display == policy && c.rows[end].foolOpen))
                        break;
                    ++count;
                }
                const auto label = entry.nick + " · " + std::to_string(count) +
                                   (count == 1 ? " message" : " messages");
                project(index, false, true, open, index, end, label, policy);
                for (size_t i = index + 1; i < end; ++i) {
                    const auto &member = buffer.messages[i];
                    const auto memberPolicy =
                        projectionPolicy(buffer, member, sourceContext(buffer, member));
                    const bool minimized = memberPolicy == policy;
                    project(i, !open || !minimized, false, open && minimized, index,
                            open && !minimized ? i + 1 : end, {}, memberPolicy);
                }
                index = end;
                continue;
            }
            if (hiddenByPresence(index) || policy == FoolDisplay::Dimmed ||
                buffer.kind != "channel" || !typedActivity(entry)) {
                project(index, hiddenByPresence(index), false, false, absent, absent, {}, policy);
                ++index;
                continue;
            }
            const size_t retainedEnd = appendFrom != absent &&
                                               c.rows[index].activityBegin == index &&
                                               c.rows[index].activityEnd == appendFrom
                                           ? appendFrom
                                           : index + 1;
            size_t end = retainedEnd;
            size_t count = retainedEnd > index + 1 ? c.rows[index].activityCount : 1;
            const auto day = displayDay(entry.timestamp);
            while (end < c.rows.size()) {
                const auto &next = buffer.messages[end];
                if (next.presence && next.own && next.activity == ActivityKind::Join) {
                    ++end;
                    continue;
                }
                if (end == c.divider || !typedActivity(next) || foolish(buffer, next) ||
                    (mode == PresenceMode::Smart && !smartEligible[end]) ||
                    displayDay(next.timestamp) != day)
                    break;
                ++count;
                ++end;
            }
            c.rows[index].activityCount = count;
            const bool summary = mode == PresenceMode::Smart && count > 1;
            bool expanded = false;
            if (summary) {
                if (retainedEnd > index + 1)
                    expanded = c.rows[index].activityExpanded;
                for (size_t i = retainedEnd > index + 1 ? retainedEnd : index; i < end; ++i)
                    if (!(buffer.messages[i].presence && buffer.messages[i].own &&
                          buffer.messages[i].activity == ActivityKind::Join))
                        expanded = expanded || c.rows[i].activityOpen;
            }
            const auto label = summary ? std::to_string(count) + " channel events" : "";
            project(index, mode == PresenceMode::Hidden, summary, expanded, index, end, label);
            if (retainedEnd > index + 1) {
                if (mode == PresenceMode::All || expanded) {
                    const auto &tail = c.rows[retainedEnd - 1];
                    previous = tail.hiddenActivity ? tail.previousVisible : retainedEnd - 1;
                    unreadPending = false;
                } else if (mode == PresenceMode::Hidden && c.divider >= index &&
                           c.divider < retainedEnd)
                    unreadPending = true;
            }
            for (size_t i = retainedEnd; i < end; ++i) {
                const auto &member = buffer.messages[i];
                const bool ownJoin =
                    member.presence && member.own && member.activity == ActivityKind::Join;
                // A hidden own JOIN must not skip later visible members of an expanded run.
                project(i, ownJoin || mode == PresenceMode::Hidden || (summary && !expanded), false,
                        !ownJoin && expanded, index, ownJoin ? i + 1 : end, {});
            }
            index = end;
        }
        c.projectedPresence = mode;
        c.projectionFrom = absent;
    }
    void toggleActivity(uint64_t identity) {
        const auto *buffer = current();
        const size_t index = identityIndex(identity);
        if (!buffer || pane.buffer != active || !cache || index >= cache->rows.size() ||
            index >= buffer->messages.size() ||
            cache->messagesRevision != buffer->messagesRevision ||
            !cache->rows[index].activitySummary)
            return;
        const auto &row = cache->rows[index];
        const bool open = !row.activityExpanded;
        if (row.foolFold &&
            (!revealPolicyCurrent(*buffer) ||
             foolPolicy(*buffer, buffer->messages[index]) != FoolDisplay::Minimized))
            return;
        for (size_t i = row.activityBegin; i < row.activityEnd; ++i) {
            auto &member = cache->rows[i];
            if (row.foolFold) {
                if (member.display == FoolDisplay::Minimized)
                    member.foolOpen = open;
            } else
                member.activityOpen = open;
        }
        size_t first = row.activityBegin;
        // Adjacent open and closed runs may coalesce after an explicit toggle.
        if (row.foolFold && row.previousVisible < first) {
            const auto &prior = cache->rows[row.previousVisible];
            if (prior.display == FoolDisplay::Minimized)
                first = prior.activityBegin;
        }
        cache->projectionFrom = std::min(cache->projectionFrom, first);
        pane.following = false;
        view.markLayoutDirty();
    }
    void rebuild(const Buffer &buffer, const Geometry &g, float width,
                 bool classifyArrivals = true) {
        auto &c = *cache;
        const size_t previousCount = c.rows.size();
        const bool markerChanged = c.marker != buffer.readMarker ||
                                   c.windowActive != windowActive || c.unreadCount != buffer.unread;
        const auto mode = effectivePresenceMode(model.settings, buffer.id, buffer.target);
        std::string foolPolicy = privacyPolicy(buffer);
        const bool policyChanged = c.foolPolicy != foolPolicy;
        if (policyChanged) {
            c.foolPolicy = std::move(foolPolicy);
            c.revealedFoolRules = model.settings.foolRules;
            c.revealedBufferFools = model.settings.bufferFools;
            c.revealedFoolDisplay = model.settings.foolDisplay;
            c.revealedFoolMapping = foolCaseMapping(model, buffer.server);
            c.revealedFoolServer = buffer.server;
            c.revealedFoolTarget = buffer.target;
            for (auto &row : c.rows)
                row.foolOpen = false;
            cancelFocusReveal();
            navigationRevealIdentity = selectedIdentity = 0;
            selectedIndexHint = absent;
            clearTextSelection();
            closePopup();
        }
        const auto network = model.networks.find(buffer.server);
        const std::string_view mapping =
            network == model.networks.end() ? std::string_view("rfc1459")
                                            : std::string_view(network->second.caseMapping);
        const bool smartInputsChanged = c.participationRevision != buffer.participationRevision ||
                                        c.smartCaseMapping != mapping;
        const bool modeChanged = c.projectedPresence != mode || policyChanged ||
                                 (mode == PresenceMode::Smart && smartInputsChanged);
        const bool reflow = c.width != width || c.geometry.key != g.key || policyChanged;
        if (reflow) {
            const float widthRatio =
                c.width > 1 ? std::clamp(c.width / std::max(1.f, width), .25f, 4.f) : 1;
            const float fontRatio = c.geometry.font > 0 ? g.font / c.geometry.font : 1;
            c.heights.clear();
            for (auto &row : c.rows) {
                if (!row.hiddenActivity) {
                    row.height -= c.geometry.spacing(row.presence);
                    if (widthRatio != 1 || fontRatio != 1)
                        row.height =
                            std::max(double(24 * g.scale), row.height * widthRatio * fontRatio);
                    row.height += g.spacing(row.presence);
                }
                row.measured = false;
                row.fragments.clear();
                row.lines.clear();
                c.heights.append(row.height);
            }
            c.width = width;
            c.geometry = g;
            ++c.revision;
        }
        // A stable identity epoch permits tail growth without rebuilding existing rows.
        const bool identityChanged = c.messagesRevision != buffer.messagesRevision;
        bool appendOnly = !identityChanged && c.rows.size() <= buffer.messages.size();
        if (appendOnly && !c.rows.empty())
            appendOnly =
                c.rows.front().key == ui_logic::messageKey(buffer.messages.front()) &&
                c.rows.back().key == ui_logic::messageKey(buffer.messages[c.rows.size() - 1]);
        const bool changed =
            identityChanged || c.rows.size() != buffer.messages.size() ||
            (!c.rows.empty() &&
             (c.rows.front().key != ui_logic::messageKey(buffer.messages.front()) ||
              c.rows.back().key != ui_logic::messageKey(buffer.messages.back())));
        std::string newest;
        if (changed && !buffer.messages.empty())
            newest = ui_logic::messageKey(buffer.messages.back());
        const bool unsettled = focusRevealTarget || c.pendingArrivals > 0;
        const bool observeArrivals =
            classifyArrivals && c.initialized && (!pane.following || unsettled);
        auto observeArrival = [&](size_t index, Row &row) {
            const auto &entry = buffer.messages[index];
            if (game && (game->climbing() || game->jumping()) && entry.liveChat && !entry.history &&
                !entry.own && entry.arrival > game->started() &&
                furnaceMessageEligible(model, buffer, entry)) {
                game->noteArrival(model.now);
                if (c.furnaceArrivals.size() < 32)
                    c.furnaceArrivals.push_back(
                        {row.focusIdentity, index,
                         ArrivalClock::now() + std::chrono::milliseconds(350)});
            }
            if (classifyArrivals && !switched && c.initialized && !typingActive &&
                typingExpansion > 0 && !entry.own && !entry.history && !entry.pending &&
                !entry.presence && !foolish(buffer, entry)) {
                const auto network = model.networks.find(buffer.server);
                const auto mapping = network == model.networks.end()
                                         ? std::string_view{"rfc1459"}
                                         : std::string_view{network->second.caseMapping};
                const auto nick = irc::casefold(entry.nick, mapping);
                if (std::any_of(
                        typingParticipants.begin(), typingParticipants.end(),
                        [&](const auto &typer) { return irc::casefold(typer, mapping) == nick; })) {
                    if (auto *manager = view.animationManager())
                        manager->cancelForOwner(typing);
                    typingAnimation = 0;
                    typingExpansion = 0;
                }
            }
            // Restored unread survives hydration; later history replay is not a new arrival.
            row.unreadEligible = (buffer.unread > 0 || !unreadAuthor(buffer, entry)) &&
                                 (!entry.history || (!c.initialized && entry.arrival == 0));
            // Only newly observed live entries animate; retained row identity owns the lifetime.
            if (classifyArrivals && !switched && pane.following && effectivelyVisible() &&
                c.initialized && !entry.history && !entry.presence && entry.arrival > 0 &&
                model.now >= entry.arrival && !model.settings.reducedMotion &&
                model.settings.fx != FxLevel::Off &&
                (!entry.own || (g.conversation && (entry.pending || !entry.label.empty()) &&
                                (!entry.handoff || entry.handoff->pane == pane.id)))) {
                const double age = model.now - entry.arrival;
                if (age < (entry.own
                               ? fx::outgoingArrivalWindow
                               : fx::messageIncomingDuration(model.settings.incomingDurationMs)) &&
                    !foolish(buffer, entry)) {
                    row.entranceStarted = model.now;
                    c.arrivals.push_back(index);
                }
            }
            if (observeArrivals && !entry.own && !entry.history && !entry.pending &&
                !entry.presence && unreadAuthor(buffer, entry)) {
                if (unsettled)
                    ++c.pendingArrivals;
                else
                    ++pane.unseen;
            }
        };
        if (changed && !appendOnly) {
            std::vector<Row> rows;
            rows.reserve(buffer.messages.size());
            for (size_t i = 0; i < buffer.messages.size(); ++i) {
                auto key = ui_logic::messageKey(buffer.messages[i]);
                size_t existing = absent;
                if (const auto found = c.keys.find(key); found != c.keys.end() &&
                                                         found->second < c.rows.size() &&
                                                         c.rows[found->second].focusIdentity)
                    existing = found->second;
                if (existing == absent && !buffer.messages[i].id.empty())
                    if (const auto found = c.ids.find(buffer.messages[i].id);
                        found != c.ids.end() && found->second < c.rows.size() &&
                        c.rows[found->second].id == buffer.messages[i].id &&
                        c.rows[found->second].focusIdentity)
                        existing = found->second;
                if (existing == absent) {
                    rows.push_back(estimate(buffer, i, g, width));
                    observeArrival(i, rows.back());
                } else {
                    rows.push_back(std::move(c.rows[existing]));
                    c.rows[existing].focusIdentity = 0;
                    rows.back().key = std::move(key);
                    rows.back().measured = false;
                    rows.back().fragments.clear();
                    rows.back().lines.clear();
                }
                rows.back().id = buffer.messages[i].id;
            }
            if (mediaController)
                for (const auto &retired : c.rows)
                    if (retired.focusIdentity)
                        mediaController->bind(retired.focusIdentity, "", false);
            c.rows = std::move(rows);
            c.keys.clear();
            c.ids.clear();
            c.heights.clear();
            for (size_t i = 0; i < c.rows.size(); ++i) {
                if (c.rows[i].unread) {
                    c.rows[i].height -= g.unread;
                    c.rows[i].unread = false;
                }
                c.keys.emplace(c.rows[i].key, i);
                c.ids[c.rows[i].id] = i;
                c.heights.append(c.rows[i].height);
            }
            c.materialized.clear();
            c.divider = absent;
            c.marker.clear();
            ++c.revision;
        } else if (changed) {
            c.keys.reserve(buffer.messages.size());
            c.ids.reserve(buffer.messages.size());
            for (size_t i = c.rows.size(); i < buffer.messages.size(); ++i) {
                c.rows.push_back(estimate(buffer, i, g, width));
                observeArrival(i, c.rows.back());
                c.keys.emplace(c.rows.back().key, i);
                c.ids[c.rows.back().id] = i;
                c.heights.append(c.rows.back().height);
            }
            ++c.revision;
        }
        if (!newest.empty())
            c.newest = std::move(newest);
        c.messagesRevision = buffer.messagesRevision;
        if (changed || markerChanged || policyChanged) {
            const auto oldDivider = c.divider;
            if (c.unreadCount > 0 && buffer.unread == 0 &&
                (!policyChanged || c.marker != buffer.readMarker))
                for (auto &row : c.rows)
                    row.unreadEligible = false;
            c.marker = buffer.readMarker;
            c.windowActive = windowActive;
            c.unreadCount = buffer.unread;
            c.divider = absent;
            if (!windowActive && buffer.unread > 0) {
                for (size_t n = buffer.messages.size(); n > 0; --n)
                    if (buffer.messages[n - 1].id == c.marker ||
                        (c.marker.starts_with("local:") &&
                         std::string_view(c.marker).substr(6) == buffer.messages[n - 1].id) ||
                        (!c.marker.empty() && buffer.messages[n - 1].time == c.marker)) {
                        c.divider = n;
                        break;
                    }
                // Unread counts exclude own messages and activity, not simply tail rows.
                // They also keep a stale durable marker from including already-read rows.
                size_t counted = absent;
                int remaining = buffer.unread;
                for (size_t n = buffer.messages.size(); n > 0; --n) {
                    const auto &entry = buffer.messages[n - 1];
                    if (!entry.own && !entry.presence && unreadAuthor(buffer, entry)) {
                        counted = n - 1;
                        if (--remaining == 0)
                            break;
                    }
                }
                if (c.divider == absent || (counted != absent && counted > c.divider))
                    c.divider = counted;
                while (c.divider < buffer.messages.size()) {
                    const auto &entry = buffer.messages[c.divider];
                    if (!entry.own && !entry.pending && !entry.presence &&
                        c.rows[c.divider].unreadEligible && unreadAuthor(buffer, entry))
                        break;
                    ++c.divider;
                }
                if (c.divider == buffer.messages.size())
                    c.divider = absent;
            }
            for (const auto index : {oldDivider, c.divider})
                if (index < c.rows.size()) {
                    auto &row = c.rows[index];
                    const bool unread = index == c.divider;
                    if (row.unread != unread) {
                        const double delta = (unread ? 1 : -1) * g.unread;
                        row.height += delta;
                        c.heights.add(index, delta);
                        row.unread = unread;
                        row.measured = false;
                    }
                }
        }
        if (!appendOnly || smartInputsChanged) {
            c.smartEligible.clear();
            c.smartActivity.clear();
            c.smartCaseMapping = mapping;
        }
        if (mode == PresenceMode::Smart && c.smartEligible.size() < buffer.messages.size())
            extendSmartPresence(buffer, mapping);
        if (!changed && !modeChanged && std::ranges::any_of(c.materialized, [&](size_t index) {
                const auto &entry = buffer.messages[index];
                return c.rows[index].display !=
                       projectionPolicy(buffer, entry, sourceContext(buffer, entry));
            }))
            c.projectionFrom = 0;
        if (changed || reflow || markerChanged || modeChanged || c.projectionFrom != absent) {
            size_t first = 0;
            if (!reflow && !markerChanged && !modeChanged && appendOnly) {
                first = c.projectionFrom;
                if (changed && previousCount) {
                    const auto &tail = c.rows[previousCount - 1];
                    first = std::min(first, tail.activityBegin == absent ? previousCount - 1
                                                                         : tail.activityBegin);
                }
                if (first == absent)
                    first = 0;
            }
            const size_t appendFrom = changed && appendOnly && !reflow && !markerChanged &&
                                              !modeChanged && c.projectionFrom == absent
                                          ? previousCount
                                          : absent;
            projectActivities(buffer, g, width, mode, first, reflow, appendFrom);
            c.gapKey.clear();
        }
        std::string gapKey = g.key + ":" + c.foolPolicy + ":" + std::to_string(int(mode)) + ":" +
                             std::to_string(buffer.messagesRevision) + ":" +
                             std::to_string(c.rows.size()) + ":" +
                             std::to_string(buffer.participationRevision);
        gapKey += gapState(buffer);
        if (gapKey != c.gapKey) {
            const auto setGapHeight = [&](size_t index, float height) {
                auto &row = c.rows[index];
                const double oldHeight = row.height;
                const bool grouped = row.grouped;
                row.height = std::max(0., row.height - row.gapHeight) + height;
                row.gapHeight = height;
                rowState(row, buffer, index);
                if (grouped != row.grouped)
                    estimateHeight(row, buffer, index, g, width);
                row.measured = false;
                c.heights.add(index, row.height - oldHeight);
            };
            if (!c.gaps.empty())
                for (size_t index = 0; index < c.rows.size(); ++index)
                    if (c.rows[index].gapHeight > 0)
                        setGapHeight(index, 0);
            c.gaps.clear();
            for (const auto &gap : buffer.historyState.gaps) {
                if (gap.id <= 0)
                    continue;
                size_t index = 0;
                if (!gap.newer.id.empty()) {
                    const auto found = c.keys.find("message:" + gap.newer.id);
                    if (found != c.keys.end())
                        index = found->second;
                    else {
                        const auto message = std::find_if(
                            buffer.messages.begin(), buffer.messages.end(),
                            [&](const auto &entry) { return entry.id == gap.newer.id; });
                        if (message != buffer.messages.end())
                            index = size_t(message - buffer.messages.begin());
                    }
                }
                if (gap.newer.id.empty() && !gap.newer.time.empty()) {
                    const auto found = std::find_if(
                        buffer.messages.begin(), buffer.messages.end(),
                        [&](const auto &message) { return message.time == gap.newer.time; });
                    if (found != buffer.messages.end())
                        index = size_t(found - buffer.messages.begin());
                }
                while (index < c.rows.size() && c.rows[index].hiddenActivity)
                    ++index;
                // A pruned or privacy-hidden boundary leaves an honest loaded-edge marker.
                if (index == c.rows.size())
                    index = absent;
                c.gaps.push_back({gap.id, index, gap.unavailable,
                                  index < c.rows.size() ? c.rows[index].gapHeight : 0});
                if (index < c.rows.size())
                    setGapHeight(index, c.rows[index].gapHeight +
                                            std::max(32 * g.scale, g.header + 8 * g.scale));
            }
            c.gapKey = std::move(gapKey);
        }
        c.initialized = true;
        c.participationRevision = buffer.participationRevision;
    }
    void reconcileBuffer(Cache &baseline, const Buffer &buffer, bool classifyArrivals) {
        const size_t anchor =
            baseline.heights.at(std::max(0., double(baseline.scroll - baseline.header)));
        uint64_t anchorIdentity = 0;
        double oldBodyTop = 0, oldBodyHeight = 0;
        if (!baseline.following && anchor < baseline.rows.size()) {
            anchorIdentity = baseline.rows[anchor].focusIdentity;
            oldBodyTop = baseline.header + baseline.heights.prefix(anchor) +
                         baseline.rows[anchor].gapHeight + baseline.rows[anchor].bodyOffset;
            oldBodyHeight = baseline.rows[anchor].bodyHeight;
        }
        auto *activeCache = std::exchange(cache, &baseline);
        rebuild(buffer, baseline.geometry, baseline.width, classifyArrivals);
        cache = activeCache;
        if (anchorIdentity) {
            size_t relocated = anchor;
            if (relocated >= baseline.rows.size() ||
                baseline.rows[relocated].focusIdentity != anchorIdentity)
                for (relocated = 0; relocated < baseline.rows.size(); ++relocated)
                    if (baseline.rows[relocated].focusIdentity == anchorIdentity)
                        break;
            if (relocated < baseline.rows.size())
                baseline.scroll = ui_logic::anchoredBodyScroll(
                    baseline.scroll, oldBodyTop,
                    baseline.header + baseline.heights.prefix(relocated) +
                        baseline.rows[relocated].gapHeight + baseline.rows[relocated].bodyOffset,
                    oldBodyHeight, baseline.rows[relocated].bodyHeight, false);
        }
    }

    double measure(Renderer &renderer, const Buffer &buffer, size_t index) {
        auto &c = *cache;
        auto &row = c.rows[index];
        if (row.hiddenActivity)
            return 0;
        c.prepared.push_back(index);
        const auto &entry = buffer.messages[index];
        const bool emote = entry.action && !entry.presence;
        const bool notice = typedActivity(entry);
        const bool collapsed = row.activitySummary && !row.activityExpanded;
        const auto &g = c.geometry;
        const bool stackedEmote = emote && g.channel && !g.inlineChannel;
        rowState(row, buffer, index);
        const bool friendAuthor = this->friendAuthor(buffer, entry) && readable(buffer, index);
        const auto fingerprint = rowFingerprint(buffer, index, row, friendAuthor);
        if (row.measured && row.signature == fingerprint && row.fragmentsReady)
            return 0;
        const double oldHeight = row.height;
        row.signature = fingerprint;
        row.clockLabel = row.showClock ? clockText(entry, g.twelveHour, g.seconds) : "";
        if (row.showClock && notice)
            row.clockLabel.insert(0, activityClockPrefix);
        row.dateLabel.clear();
        if (row.day) {
            row.dateLabel = localDate(entry.timestamp, g.dateFormat);
            if (row.dateLabel.empty())
                row.dateLabel = "Undated history";
            const auto metrics = renderer.measureText(row.dateLabel, 12 * g.scale, g.dateStyle, 0, 1);
            row.dateWidth = metrics.width + 16 * g.scale;
            row.dateHeight = metrics.bottom - metrics.top + 8 * g.scale;
        }
        row.id = entry.id;
        c.ids[row.id] = index;
        row.friendAuthor = friendAuthor;
        if (row.foolFold && collapsed) {
            estimateHeight(row, buffer, index, g, c.width);
            row.prefixWidth = g.activityChevron();
            const auto ink = themeForegroundColor("on_surface_variant");
            row.backdrop = {themeConversationBackdrop(),
                            over(themeConversationBackdrop(), denseBackground(entry, true))};
            for (size_t i = 0; i < row.backdrop.size(); ++i)
                row.bodyInk[i] = themePairedForeground(row.backdrop[i], ink);
            const float available = std::max(1.f, c.width - g.sideInsets(false) - row.prefixWidth -
                                                      2 * g.activityPadding());
            const auto &font = themeMessageFont();
            const auto text =
                renderer.measureText(row.activityLabel, g.activityFont, font, available, 1,
                                     TextAlign::Start, TextEllipsize::End);
            row.contentWidth = std::clamp(text.width, 1.f, available);
            row.surfaceWidth = row.prefixWidth + row.contentWidth + 2 * g.activityPadding();
            row.selectionWidth = row.surfaceWidth;
            row.fragments.clear();
            Fragment fragment;
            auto *escaped =
                g_markup_escape_text(row.activityLabel.data(), row.activityLabel.size());
            fragment.text = escaped;
            g_free(escaped);
            fragment.font = font;
            fragment.width = row.contentWidth;
            fragment.height = row.bodyHeight;
            fragment.baseline = (row.bodyHeight - text.bottom - text.top) * .5f;
            row.fragments.push_back(std::move(fragment));
            row.quoteAuthor.clear();
            row.previewUrl.clear();
            row.quoteHeight = row.footerHeight = row.previewHeight = 0;
            row.contentEnd = row.bodyOffset + row.bodyHeight;
            row.urlReplaced = false;
            row.fragmentsReady = row.measured = true;
            row.revision = ++c.revision;
            c.heights.add(index, row.height - oldHeight);
            return row.height - oldHeight;
        }
        const auto &metrics = g.metrics;
        const float padding = notice ? g.activityPadding() : g.padding(entry.presence);
        const float paddingY = notice ? g.activityPaddingY() : g.paddingY(entry.presence);
        row.prefixWidth = notice ? 0 : g.prefixWidth(entry.presence);
        float availableBody = activityBodyWidth(row, entry, g, c.width);
        if (stackedEmote) {
            const float prefix = g.compactAvatarInset() + (row.showClock ? g.timeGutter : 0);
            availableBody = std::max(1.f, availableBody + row.prefixWidth - prefix);
            row.prefixWidth = prefix;
        }
        const float friendExtent = row.friendAuthor ? 18 * g.scale : 0;
        row.emotePrefix = 0;
        if (emote && (g.bubbles || stackedEmote)) {
            const float avatarInset = g.authorAvatarInset();
            const float width = std::max(0.f, availableBody - avatarInset);
            const float trailing = friendExtent + 8 * g.scale;
            const float name =
                std::ceil(renderer.measureText(entry.nick, g.font, messagePrefixFont(true)).width);
            const float shortPrefix =
                std::min(name, g.font) + g.actionMarkerWidth(width) + trailing;
            const float limit = std::max(width * .45f, std::min(shortPrefix, width - 3 * g.font));
            row.emotePrefix =
                avatarInset +
                std::min(limit, name + g.actionMarkerWidth(limit - trailing) + trailing);
        }
        row.prefixWidth += row.emotePrefix;
        const float bodyMax = std::max(1.f, availableBody - row.emotePrefix);
        const Color normal =
            entry.deleted || entry.presence    ? themeForegroundColor("on_surface_variant")
            : entry.own && g.bubbles && !emote ? themeForegroundColor("on_primary_container")
                                               : themeForegroundColor("on_surface");
        const auto metadata = themeForegroundColor("on_surface_variant");
        for (size_t hover = 0; hover < row.backdrop.size(); ++hover) {
            row.backdrop[hover] = rowBackdrop(g, entry, hover != 0);
            row.bodyInk[hover] = themePairedForeground(row.backdrop[hover], normal);
            row.metadataInk[hover] = themePairedForeground(row.backdrop[hover], metadata);
        }
        auto document = parseIrcFormatting(collapsed       ? std::string_view(row.activityLabel)
                                           : entry.deleted ? std::string_view("Message deleted")
                                                           : entry.text,
                                           normal, themeForegroundColor("surface_container"));
        if (emote)
            for (auto &run : document.runs)
                run.style.italic = true;
        const float textWidth =
            !entry.presence && g.reading ? std::min(bodyMax, g.proseWidth) : bodyMax;
        auto layout =
            wrap(renderer, document, notice ? g.activityFont : g.font, textWidth,
                 themeMessageFont(), notice ? g.activityLine : g.bodyLine,
                 model.settings.messageWrapColumns, model,
                 sourceContext(buffer, entry) ? *sourceContext(buffer, entry) : buffer, entry.nick,
                 entry.mentionNick, row.mentionHighlight, row.backdrop, normal);
        const auto previewLinks = detectLinks(document);
        row.previewUrl = previewLinks.empty() ? std::string{} : previewLinks.front().url;
        if (mediaController)
            mediaController->bind(row.focusIdentity, row.previewUrl,
                                  readable(buffer, index) && !entry.presence && !entry.deleted &&
                                      !foolish(buffer, entry),
                                  true, sourceServer(buffer, entry));
        row.bodyHeight = layout.height;
        row.fragmentsReady = true;
        row.selectionGeometryReady = false;
        row.quoteAuthor.clear();
        row.quoteMarkup.clear();
        row.quoteWidth = row.quoteHeight = row.quoteAuthorHeight = row.quoteExcerptHeight = 0;
        const auto *parent = readable(buffer, index) && !entry.reply.empty()
                                 ? quotedMessage(buffer, entry)
                                 : nullptr;
        if (readable(buffer, index) && !entry.reply.empty() && !omitQuote(buffer, entry, parent)) {
            const bool exposed = parent && quoteReadable(buffer, entry, *parent);
            row.quoteAuthor = exposed ? parent->nick : "Reply";
            row.quoteColor = exposed ? nickColor(model, parent->nick, sourceServer(buffer, entry))
                                     : themeForegroundColor("on_surface_variant");
            auto document = parseIrcFormatting(
                exposed                     ? std::string_view(parent->text)
                : parent && parent->deleted ? std::string_view("Message deleted")
                : parent                    ? std::string_view("Message hidden")
                                            : std::string_view("Message unavailable"),
                themeForegroundColor("on_surface"), themeSurfaceColor("surface_container"));
            ircSingleParagraph(document);
            for (auto &run : document.runs)
                if (!run.style.foreground && run.style.background)
                    run.style.foreground = themePairedForeground(
                        *run.style.background, themeForegroundColor("on_surface"));
            row.quoteMarkup = ircMarkup(document);
            // The quoted parent is context, not a second full-width message.
            const float inset = 24 * g.scale;
            const float limit = std::min(bodyMax, std::max(inset + g.metadataFont, g.proseWidth));
            auto authorFont = themeMessageFont();
            authorFont.weight = FontWeight::Bold;
            const float author =
                renderer.measureText(row.quoteAuthor, g.metadataFont, authorFont).width;
            const float excerpt = renderer
                                      .measureText(row.quoteMarkup, g.metadataFont,
                                                   themeMessageFont(), std::max(1.f, limit - inset),
                                                   2, TextAlign::Start, TextEllipsize::End, true)
                                      .width;
            row.quoteWidth = std::min(limit, std::ceil(std::max(author, excerpt)) + inset);
            const float inner = std::max(1.f, row.quoteWidth - inset);
            row.quoteAuthorHeight =
                renderer.measureText(row.quoteAuthor, g.metadataFont, authorFont, inner, 1)
                    .layoutHeight;
            row.quoteExcerptHeight =
                renderer
                    .measureText(row.quoteMarkup, g.metadataFont, themeMessageFont(), inner, 2,
                                 TextAlign::Start, TextEllipsize::End, true)
                    .layoutHeight;
            row.quoteHeight = row.quoteAuthorHeight + row.quoteExcerptHeight + 16 * g.scale;
        }
        row.contentWidth = bodyMax;
        row.authorWidth = row.authorCenter = row.authorHeader = 0;
        if (!collapsed && g.bubbles && g.nickVisible(row.grouped, entry.presence) && !emote) {
            const auto author =
                renderer.measureText(entry.nick, g.metadataFont, g.nickStyle, 0, 1);
            // Match the native ink-centered Label's whole-pixel line box.
            row.authorWidth = std::ceil(std::max(author.width, author.inkRight));
            const float authorHeight = std::max(
                g.nickLine,
                std::round(std::max(author.bottom - author.top, author.inkBottom - author.inkTop)));
            row.authorCenter = authorHeight * .5f + g.scale;
            if (g.avatars) {
                const float size = g.metrics.avatarSize * g.scale;
                // The side lane can extend alongside the body. Only inline avatars need
                // the entire sprite footprint above the first line.
                const float inset = g.tight ? 0 : paddingY;
                row.authorCenter =
                    std::max(row.authorCenter, size * avatarBodyCenter(buffer, entry) - inset);
                if (g.tight)
                    row.authorHeader = size;
            }
            row.authorHeader =
                std::max(row.authorHeader, row.authorCenter + authorHeight * .5f + 4 * g.scale);
        }
        const bool footerClock = g.bubbles && !entry.presence && row.showClock;
        const bool status = g.bubbles && !entry.presence && sendIndicator(entry);
        const float statusSize = status ? g.statusSize() : 0;
        const float naturalFooter =
            g.footerVisible(entry, row.showClock) ? g.footerWidth(entry, row.showClock) : 0;
        const bool fitBubble = g.bubbles;
        row.reactions.clear();
        float reactionWidth = 0;
        const float reactionLimit =
            std::max(0.f, std::min(bodyMax, c.width - g.sideInsets(entry.presence) -
                                                g.avatarLane(entry.presence) - 2 * padding -
                                                row.prefixWidth -
                                                g.activityClockExtent(notice && row.showClock)));
        if (readable(buffer, index))
            for (const auto &[emoji, nicks] : entry.reactions) {
                const auto label = emoji + " " + std::to_string(nicks.size());
                const float width =
                    renderer.measureText(label, g.metadataFont, themeMessageFont()).width +
                    18 * g.scale;
                const float rx = row.reactions.empty() ? 0 : reactionWidth + 5 * g.scale;
                // Keep only complete chips in the first row; hidden chips have no native target.
                if (rx + width > reactionLimit)
                    break;
                std::string users;
                for (const auto &nick : nicks) {
                    if (!users.empty())
                        users += ", ";
                    users += nick;
                }
                row.reactions.push_back({emoji, label, std::move(users), rx, 0, width});
                reactionWidth = rx + width;
            }
        if (entry.presence)
            row.contentWidth = std::min(bodyMax, std::max({1.f, layout.width, reactionWidth}));
        else if (fitBubble) {
            float minimum = std::max(layout.width, naturalFooter);
            if (!row.grouped && !emote)
                minimum = std::max(minimum, g.authorAvatarInset() + row.authorWidth + friendExtent);
            minimum = std::max({minimum, row.quoteWidth, reactionWidth});
            row.contentWidth = std::min(bodyMax, std::max(1.f, minimum));
        }
        if (mediaController && !row.previewUrl.empty() && readable(buffer, index))
            row.contentWidth = std::min(bodyMax, std::max(row.contentWidth, 320 * g.scale));
        row.footerStacked = footerClock && status && naturalFooter > row.contentWidth;
        row.clockWidth = footerClock ? std::min(g.clockWidth, row.contentWidth) : 0;
        TextMetrics footerMetrics{};
        if (footerClock)
            footerMetrics =
                renderer.measureText(row.clockLabel, g.timeFont, g.timeStyle, row.clockWidth, 0,
                                     TextAlign::End, TextEllipsize::End, false);
        row.footerAscent = -footerMetrics.top;
        row.clockHeight = footerMetrics.bottom - footerMetrics.top;
        row.footerWidth =
            row.footerStacked
                ? std::max(row.clockWidth, statusSize)
                : row.clockWidth + statusSize + (row.clockWidth > 0 && status ? g.statusGap() : 0);
        row.footerHeight = row.footerStacked ? row.clockHeight + g.statusGap() + statusSize
                                             : std::max(row.clockHeight, statusSize);
        row.fragments = std::move(layout.fragments);
        row.lines = std::move(layout.lines);
        row.surfaceWidth = row.contentWidth + row.prefixWidth + 2 * padding +
                           g.activityClockExtent(notice && row.showClock) +
                           (row.activitySummary ? g.activityChevron() : 0);
        row.bodyOffset = paddingY + (row.day ? g.day : 0) +
                         (row.unread ? g.unread : 0) + g.groupGap(entry.presence, row.grouped);
        row.prefixBaseline = row.prefixAscent = row.prefixHeight = 0;
        const bool stackedHeader = !emote && g.stackedPrefix(row.grouped, entry.presence);
        const float markExtent =
            stackedHeader && sendIndicator(entry) ? g.statusGap() + g.markSize() : 0;
        if (!collapsed &&
            ((g.channel && !stackedEmote && g.nickVisible(row.grouped, entry.presence)) ||
             (g.channel && !entry.presence && row.showClock) ||
             (entry.presence && row.showClock))) {
            float descent = 0, nickInkCenter = 0;
            auto include = [&](std::string_view text, float width, TextAlign align, bool nick) {
                const auto font = nick ? messagePrefixFont(emote) : g.timeStyle;
                const float size = nick     ? (emote ? g.font : g.metadataFont)
                                   : notice ? g.activityClockFont()
                                            : g.timeFont;
                const auto measured = renderer.measureText(text, size, font, std::max(1.f, width),
                                                           1, align, TextEllipsize::End);
                row.prefixAscent = std::max(row.prefixAscent, -measured.top);
                descent = std::max(descent, measured.bottom);
                if (nick)
                    nickInkCenter = (measured.inkTop + measured.inkBottom) * .5f;
                if (stackedHeader && (!nick || !row.showClock))
                    row.authorCenter = (measured.inkTop + measured.inkBottom) * .5f;
                return std::ceil(std::max(measured.width, measured.inkRight));
            };
            const float adornments = g.compactAvatarInset() + friendExtent;
            float nickWidth = g.nickGutter - adornments - markExtent -
                              (g.ownNickPill(entry) ? 2 * g.chipPadding() : 0);
            if (row.showClock) {
                if (stackedHeader) {
                    const float limit = std::max(1.f, nickWidth - 8 * g.scale - g.metadataFont);
                    row.clockWidth =
                        std::min(limit, include(row.clockLabel, limit, TextAlign::Start, false));
                    nickWidth -= row.clockWidth + 8 * g.scale;
                } else {
                    include(row.clockLabel,
                            notice ? g.activityClockWidth : g.timeGutter - 4 * g.scale,
                            TextAlign::Start, false);
                }
            }
            if (!stackedEmote && g.nickVisible(row.grouped, entry.presence)) {
                const auto align = g.inlineChannel ? TextAlign::End : TextAlign::Start;
                nickWidth = std::max(1.f, nickWidth);
                const float marker = emote ? g.actionMarkerWidth(nickWidth) : 0;
                const float measured = include(entry.nick, nickWidth - marker, align, true);
                if (stackedHeader)
                    row.authorWidth = adornments + std::min(nickWidth, measured);
            }
            const float textHeight = row.prefixAscent + descent;
            row.prefixHeight = std::max(entry.presence ? 0.f : g.metadataHeader, textHeight);
            if (g.inlineChannel && entry.own && g.nickVisible(row.grouped, entry.presence))
                row.prefixHeight =
                    std::max(row.prefixHeight, g.metadataHeader + 2 * g.chipPaddingY());
            if (g.inlineChannel && g.nickVisible(row.grouped, entry.presence) &&
                g.compactAvatarSize() > 0) {
                const float size = g.compactAvatarSize();
                const float center = avatarBodyCenter(buffer, entry);
                const float offset = entry.own && !entry.action
                                         ? 0
                                         : row.prefixAscent + nickInkCenter - textHeight * .5f;
                row.prefixHeight =
                    std::max({row.prefixHeight, size,
                              2 * std::max(size * center - offset, size * (1 - center) + offset)});
            }
            row.prefixAscent = g.ownNickPill(entry) && g.nickVisible(row.grouped, entry.presence)
                                   ? row.prefixHeight * .5f - nickInkCenter
                                   : row.prefixAscent + (row.prefixHeight - textHeight) * .5f;
            row.prefixBaseline = row.bodyOffset + row.prefixAscent;
        }
        if (!collapsed && !emote && g.authorHeader(row.grouped, entry.presence))
            row.bodyOffset +=
                g.channel ? row.prefixHeight + g.stackedHeaderGap() : row.authorHeader;
        row.bodyOffset += row.quoteHeight;
        if (sourceCaptionVisible(buffer))
            row.bodyOffset += g.metadataHeader;
        if (!collapsed && ((emote && (g.bubbles || stackedEmote)) ||
                           (g.channel && g.inlineChannel && !entry.presence && row.prefixHeight > 0) ||
                           (entry.presence && row.showClock))) {
            const float baseline = row.fragments.empty()
                                       ? -renderer.measureFont(g.font, themeMessageFont()).top
                                       : row.fragments.front().y + row.fragments.front().baseline;
            row.bodyOffset += std::max(0.f, row.prefixAscent - baseline);
            row.prefixBaseline = row.bodyOffset + baseline;
        }
        float bodyEnd = row.bodyOffset + row.bodyHeight;
        if (!collapsed && ((g.channel && !entry.presence) || (entry.presence && row.showClock)))
            bodyEnd = std::max(bodyEnd, row.prefixBaseline - row.prefixAscent + row.prefixHeight);
        if (stackedEmote)
            bodyEnd = std::max(bodyEnd, row.bodyOffset + g.compactAvatarSize());
        row.selectionWidth = row.contentWidth;
        if (!g.bubbles && !entry.presence) {
            row.selectionWidth = std::max(layout.width, row.quoteWidth);
            if (!row.previewUrl.empty() || !entry.reactions.empty())
                row.selectionWidth = row.contentWidth;
            row.selectionWidth += row.prefixWidth;
            if (stackedHeader) {
                const float metadataWidth = row.authorWidth + markExtent +
                                            (row.showClock ? row.clockWidth + 8 * g.scale : 0);
                row.selectionWidth = std::max(row.selectionWidth, metadataWidth);
            }
            row.selectionWidth =
                std::min(row.surfaceWidth, std::max(1.f, row.selectionWidth + 2 * padding));
        }
        row.previewHeight =
            mediaController && readable(buffer, index)
                ? mediaController->measure(renderer, row.focusIdentity, row.contentWidth, g.scale)
                : 0;
        const auto firstText = document.text.find_first_not_of(" \t\r\n");
        const auto lastText = document.text.find_last_not_of(" \t\r\n");
        row.urlReplaced =
            row.previewHeight > 0 && mediaController &&
            mediaController->replacesUrl(row.focusIdentity) && firstText != std::string::npos &&
            std::string_view(document.text).substr(firstText, lastText - firstText + 1) ==
                row.previewUrl;
        if (row.urlReplaced) {
            row.bodyHeight = 0;
            bodyEnd =
                std::max(row.bodyOffset, row.prefixBaseline - row.prefixAscent + row.prefixHeight);
        }
        row.previewOffset = bodyEnd + (row.previewHeight > 0 && !row.urlReplaced ? 6 * g.scale : 0);
        if (row.previewHeight > 0)
            bodyEnd = row.previewOffset + row.previewHeight;
        for (auto &reaction : row.reactions)
            reaction.y = bodyEnd;
        if (!row.reactions.empty())
            bodyEnd += g.reaction;
        row.contentEnd = bodyEnd;
        if (g.failureBelow(entry, row.grouped))
            bodyEnd += g.markSize() + g.footerGap();
        if (!collapsed && g.stackedPrefix(row.grouped, entry.presence) && g.avatars)
            bodyEnd =
                std::max(bodyEnd, row.prefixBaseline - row.prefixAscent +
                                      g.stackedAvatarY(row.prefixHeight) + g.compactAvatarSize());
        const float footer =
            g.footerVisible(entry, row.showClock) ? row.footerHeight + g.footerGap() : 0;
        row.height = bodyEnd + footer + paddingY;
        if (g.bubbles && g.avatars && !row.grouped && !entry.presence)
            row.height =
                std::max(row.height, double((row.day ? g.day : 0) + (row.unread ? g.unread : 0) +
                                            g.groupGap(entry.presence, row.grouped) +
                                            metrics.avatarSize * g.scale));
        if (g.footerVisible(entry, row.showClock))
            row.footerOffset = float(row.height) - paddingY - row.footerHeight;
        row.height += g.rowGap(entry.presence);
        row.height += row.gapHeight;
        row.measured = true;
        row.revision = ++c.revision;
        c.heights.add(index, row.height - oldHeight);
        return row.height - oldHeight;
    }

    Image *renderActionMarker(Renderer &renderer, Node &parent, float x, float centerY, float size,
                              Color ink) {
        static const auto path = paths::assetPath("action-star.svg").string();
        auto marker = std::make_unique<Image>();
        auto *result = marker.get();
        marker->setSourceFile(renderer, path, static_cast<int>(size));
        marker->setTint(ink);
        marker->setPosition(x, centerY - size * .5f);
        marker->setSize(size, size);
        marker->setHitTestVisible(false);
        parent.addChild(std::move(marker));
        return result;
    }

    Glyph *friendGlyph(Node &parent, float x, float y, float size, Color color) {
        auto hit = std::make_unique<InputArea>();
        hit->setPosition(x, y);
        hit->setSize(size, size);
        hit->setAcceptedButtons(0);
        hit->setTooltip("Friend");
        auto glyph = std::make_unique<Glyph>();
        auto *result = glyph.get();
        glyph->setGlyph("star");
        glyph->setGlyphSize(size);
        glyph->setColor(color);
        glyph->setSize(size, size);
        glyph->setHitTestVisible(false);
        hit->addChild(std::move(glyph));
        parent.addChild(std::move(hit));
        return result;
    }
    Label *label(Node &parent, std::string_view text, float x, float y, float width, float size,
                 Color color, const TextFont &font, std::string tooltip = {},
                 std::optional<ColorRole> role = {}) {
        auto child = std::make_unique<Label>();
        auto *node = child.get();
        node->setPassiveTouchPress(true);
        node->setFocusOnPointerPress(false);
        node->setText(text);
        node->setFontSize(size);
        setTextFont(*node, font);
        node->setMaxLines(1);
        node->setMaxWidth(std::max(1.f, width));
        if (role)
            node->setColor(colorSpecFromRole(*role));
        else
            node->setColor(color);
        node->setPosition(x, y);
        if (!tooltip.empty())
            node->setTooltip(std::move(tooltip));
        parent.addChild(std::move(child));
        return node;
    }
    RectNode *rectangle(Node &parent, float x, float y, float width, float height, Color color,
                        float radius = 0) {
        auto node = std::make_unique<RectNode>();
        node->setPosition(x, y);
        node->setSize(width, height);
        RoundedRectStyle style{};
        style.fill = color;
        style.radius = std::min({radius, width * .5f, height * .5f});
        node->setStyle(style);
        node->setHitTestVisible(false);
        auto *observer = node.get();
        parent.addChild(std::move(node));
        return observer;
    }
    float avatarBodyCenter(const Buffer &buffer, const Message &entry) const {
        if (model.settings.avatarStyle == "monogram" || model.settings.avatarStyle == "initials")
            return .5f;
        const auto *source = sourceContext(buffer, entry);
        const auto network = model.networks.find(source ? source->server : buffer.server);
        return foundryAvatarBodyCenterY(entry.nick,
                                        network == model.networks.end()
                                            ? std::string_view("rfc1459")
                                            : std::string_view(network->second.caseMapping));
    }
    void avatar(Renderer &renderer, Slot &slot, const Message &entry, float x, float y,
                float size) {
        Node &parent = *slot.content;
        const auto &g = cache->geometry;
        const auto color =
            nickColor(model, entry.nick, sourceServer(model.buffers.at(active), entry));
        const bool monogram =
            model.settings.avatarStyle == "monogram" || model.settings.avatarStyle == "initials";
        const float radius = nativeAvatarRadius(size);
        std::unique_ptr<Image> image;
        if (!monogram)
            if (const auto *source = sourceContext(model.buffers.at(active), entry)) {
                const auto network = model.networks.find(source->server);
                const std::string_view mapping =
                    network == model.networks.end() ? std::string_view("rfc1459")
                                                    : std::string_view(network->second.caseMapping);
                image = std::make_unique<Image>();
                const float spriteY =
                    g.inlineChannel || (g.bubbles && !entry.action)
                        ? y + size * (.5f - foundryAvatarBodyCenterY(entry.nick, mapping))
                        : y;
                image->setPosition(x, spriteY);
                image->setSize(size, size);
                image->setFit(ImageFit::Contain);
                image->setRadius(radius);
                image->setHitTestVisible(false);
                if (setFoundryAvatar(*image, renderer, entry.nick, color, mapping))
                    y = spriteY;
                else
                    image.reset();
            }
        slot.avatarSprite = bool(image);
        slot.avatarBackground =
            rectangle(parent, x, y, size, size,
                      slot.avatarSprite ? themeSurfaceColor("surface_container_high")
                                        : themeSurfaceFill(brighten(color, .18f)),
                      radius);
        if (entry.own && !entry.action && g.channel && !g.inlineChannel) {
            const auto accent =
                themePairedForeground(themeConversationBackdrop(), themeForegroundColor("primary"));
            if (image)
                image->setBorder(accent, g.scale);
            else {
                auto style = slot.avatarBackground->style();
                style.border = accent;
                style.borderWidth = g.scale;
                slot.avatarBackground->setStyle(style);
            }
        }
        if (image) {
            parent.addChild(std::move(image));
        } else if (monogram) {
            const auto initial = entry.nick.empty()
                                     ? std::string("?")
                                     : entry.nick.substr(0, ui_logic::next(entry.nick, 0));
            const float fontSize = size * .55f;
            const auto metrics = renderer.measureText(initial, fontSize, themeMessageFont(), 0, 1);
            auto text = std::make_unique<TextNode>();
            slot.avatarInitial = text.get();
            text->setText(initial);
            text->setFontSize(fontSize);
            setTextFont(*text, themeMessageFont());
            text->setColor(color);
            text->setMaxLines(1);
            text->setPosition(x + size * .5f - (metrics.inkLeft + metrics.inkRight) * .5f +
                                  metrics.alignOffsetX,
                              y + size * .5f - (metrics.inkTop + metrics.inkBottom) * .5f);
            text->setSize(std::max(1.f, metrics.width),
                          std::max(1.f, metrics.bottom - metrics.top));
            text->setHitTestVisible(false);
            parent.addChild(std::move(text));
        }
    }
    static void addRowPaint(Node &content, std::unique_ptr<Node> child) {
        // Keep this plain row tree paint-sorted so tiled proxies need no per-tile sort/copy.
        const auto &children = content.children();
        const auto position =
            std::upper_bound(children.begin(), children.end(), child->zIndex(),
                             [](auto z, const auto &existing) { return z < existing->zIndex(); });
        content.insertChildAt(size_t(position - children.begin()), std::move(child));
    }
    void bind(Renderer &renderer, Slot &slot, const Buffer &buffer, size_t index) {
        auto &c = *cache;
        auto &row = c.rows[index];
        const auto &entry = buffer.messages[index];
        const bool collapsed = row.activitySummary && !row.activityExpanded;
        const bool folded = row.foolFold && collapsed;
        const bool notice = !folded && typedActivity(entry);
        const auto &g = c.geometry;
        const auto &metrics = g.metrics;
        const float friendExtent = row.friendAuthor ? 18 * g.scale : 0;
        slot.index = index;
        slot.area->setPosition(0, float(c.header + c.heights.prefix(index) + row.gapHeight));
        slot.area->setSize(c.width, float(row.height - row.gapHeight) -
                                        std::max(0.f, g.spacing(row.presence)));
        slot.area->setVisible(true);
        const bool rowReadable = readable(buffer, index);
        slot.area->setFocusable(rowReadable || row.activitySummary);
        slot.area->setCursorShape(
            (row.activitySummary && (!row.foolFold || folded)) || concealedFool(buffer, index)
                ? cursorPointer
            : textDrag.armed && textDrag.owner == row.focusIdentity ? cursorText
                                                                    : cursorArrow);
        slot.area->setTooltip(
            row.activitySummary ? row.foolFold ? (row.activityExpanded ? "Collapse " : "Expand ") +
                                                     row.activityLabel
                                  : row.activityExpanded ? "Collapse channel activity"
                                                         : "Expand channel activity"
            : concealedFool(buffer, index)           ? "Click to reveal blurred message"
            : buffer.kind == "search" && rowReadable ? "Open original message"
                                                     : "");
        const bool rebound = slot.key != row.key || slot.buffer != active;
        const bool focusRebound = slot.buffer != active || slot.focusIdentity != row.focusIdentity;
        std::string_view avatarMapping;
        if (g.avatars && model.settings.avatarStyle != "monogram" &&
            model.settings.avatarStyle != "initials")
            if (const auto *source = sourceContext(buffer, entry)) {
                const auto network = model.networks.find(source->server);
                avatarMapping = network == model.networks.end()
                                    ? std::string_view("rfc1459")
                                    : std::string_view(network->second.caseMapping);
            }
        const auto avatarColor = nickColor(model, entry.nick, sourceServer(buffer, entry));
        std::string_view sourceCaption;
        if (sourceCaptionVisible(buffer))
            if (const auto *source = sourceContext(buffer, entry))
                sourceCaption = serverDisplayName(model, source->server);
        if (!rebound && !focusRebound && slot.revision == row.revision &&
            slot.messagesRevision == c.messagesRevision &&
            slot.avatarStyle == model.settings.avatarStyle && slot.avatarMapping == avatarMapping &&
            slot.avatarColor == avatarColor && slot.policy == c.policy &&
            slot.sourceCaption == sourceCaption)
            return;
        if (slot.content)
            rememberActionFocus(slot, *slot.content);
        cancelMessagePresses(*slot.area);
        slot.key = row.key;
        slot.buffer = active;
        slot.focusIdentity = row.focusIdentity;
        if (focusRebound)
            slot.updateFocusKey();
        slot.revision = row.revision;
        slot.messagesRevision = c.messagesRevision;
        slot.avatarStyle = model.settings.avatarStyle;
        slot.avatarMapping = avatarMapping;
        slot.avatarColor = avatarColor;
        slot.policy = c.policy;
        slot.sourceCaption = sourceCaption;
        slot.text.clear();
        slot.body = nullptr;
        slot.breach = nullptr;
        slot.preview = nullptr;
        slot.selectionRects.clear();
        slot.leadingNick = nullptr;
        slot.labelInk.clear();
        slot.channelTime = nullptr;
        slot.bubbleTime = nullptr;
        slot.nickChip = slot.mentionRail = nullptr;
        slot.nickChipText = slot.mentionMarker = nullptr;
        slot.quoteAuthor = slot.quoteExcerpt = nullptr;
        slot.quoteCard = slot.quoteRail = nullptr;
        slot.friendBadge = nullptr;
        slot.actionMarker = nullptr;
        slot.avatarInitial = nullptr;
        if (focusRebound || !sendIndicator(entry))
            slot.mark = {};
        slot.mark.area = nullptr;
        slot.mark.spinner = nullptr;
        slot.mark.error = nullptr;
        slot.avatarBackground = nullptr;
        slot.roleRects.clear();
        slot.reactions.clear();
        setEntranceHitTesting(slot, true);
        if (slot.rowClip)
            slot.area->removeChild(slot.rowClip);
        if (slot.decorations)
            slot.area->removeChild(slot.decorations);
        const float top = (row.day ? g.day : 0) + (row.unread ? g.unread : 0) +
                          g.groupGap(row.presence, row.grouped);
        auto decorations = std::make_unique<Node>();
        slot.decorations = decorations.get();
        // Header controls must beat the full-row message node in native hit order,
        // without a full-height decoration box masking the message's real controls.
        slot.decorations->setSize(c.width, top);
        slot.decorations->setZIndex(1);
        addRowPaint(*slot.area, std::move(decorations));
        auto rowClip = std::make_unique<Node>();
        slot.rowClip = rowClip.get();
        rowClip->setSize(c.width, slot.area->height());
        rowClip->setClipChildren(!g.bubbles);
        addRowPaint(*slot.area, std::move(rowClip));
        auto content = std::make_unique<Node>();
        slot.content = content.get();
        slot.content->setSize(c.width, slot.area->height());
        // Traditional entrances stay inside their stable row and the scroller viewport.
        slot.area->setClipChildren(false);
        slot.rowClip->addChild(std::move(content));
        const float gap = g.rowGap(row.presence);
        const float padding = notice || folded ? g.activityPadding() : g.padding(entry.presence);
        const float avatarLane = g.avatarLane(entry.presence);
        const auto senderInk = [&](const Message &sender) {
            const auto &server = sourceServer(buffer, entry);
            return std::array{nickTextColor(model, sender.nick, server, row.backdrop[0]),
                              nickTextColor(model, sender.nick, server, row.backdrop[1])};
        };
        const auto rememberSender = [&](Label *label, const std::array<Color, 2> &ink) {
            if (!slot.leadingNick)
                slot.leadingNick = label;
            slot.labelInk.emplace_back(label, ink);
        };
        const float surfaceX =
            folded           ? g.leftInset(false)
            : notice         ? (g.chatWidth - row.surfaceWidth) * .5f
            : entry.presence ? (c.width - row.surfaceWidth) * .5f
            : entry.own && g.bubbles && !entry.action
                ? c.width - metrics.inset * g.scale - avatarLane - row.surfaceWidth
                : g.leftInset(entry.presence) + avatarLane;
        const float surfaceHeight = float(row.height - row.gapHeight) - top - gap;
        auto material = std::make_unique<MaterialNode>(MaterialKind::Message);
        slot.material = material.get();
        slot.material->setPosition(surfaceX, top);
        slot.material->setSize(row.surfaceWidth, surfaceHeight);
        slot.material->setVisible(!folded && g.bubbles && !entry.presence && !entry.action);
        slot.material->setHitTestVisible(false);
        slot.content->addChild(std::move(material));
        if (row.mentionHighlight) {
            const auto ink =
                themePairedForeground(themeConversationBackdrop(), themeForegroundColor("primary"));
            slot.mentionRail = rectangle(*slot.content, 2 * g.scale, top, 2 * g.scale,
                                         surfaceHeight, ink, g.scale);
            slot.mentionMarker = label(*slot.content, "@", 5 * g.scale, top, 13 * g.scale,
                                       12 * g.scale, ink, g.timeStyle);
            slot.mentionMarker->setHitTestVisible(false);
        }
        slot.dense = nullptr;
        if (!slot.material->visible()) {
            auto dense = std::make_unique<RectNode>();
            slot.dense = dense.get();
            dense->setPosition(surfaceX, top);
            dense->setSize(row.surfaceWidth, surfaceHeight);
            dense->setVisible(!folded &&
                              (notice || (!entry.presence && (g.dense() || entry.action))));
            dense->setHitTestVisible(false);
            dense->setZIndex(-1);
            addRowPaint(*slot.content, std::move(dense));
        }
        if (row.activitySummary) {
            auto chevron = std::make_unique<Glyph>();
            chevron->setGlyph(row.activityExpanded ? "chevron-down" : "chevron-right");
            chevron->setGlyphSize(g.statusSize());
            chevron->setColor(colorSpecFromRole(ColorRole::OnSurfaceVariant));
            chevron->setHitTestVisible(false);
            const float left = folded ? surfaceX + padding
                                      : surfaceX + row.surfaceWidth - padding - g.statusSize();
            const float center = row.foolFold
                                     ? row.bodyOffset + std::min(row.bodyHeight, g.bodyLine) * .5f
                                     : top + surfaceHeight * .5f;
            if (row.foolFold && row.activityExpanded) {
                auto control = std::make_unique<InputArea>();
                control->setPosition(left - 2 * g.scale, center - g.activityLine * .5f);
                control->setSize(g.activityChevron() + 2 * g.scale, g.activityLine);
                control->setCursorShape(cursorPointer);
                control->setTooltip("Collapse " + row.activityLabel);
                control->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT}));
                control->setFocusOnPointerPress(false);
                control->setOnClick([this, identity = row.focusIdentity](const auto &) {
                    toggleActivity(identity);
                });
                chevron->setPosition(2 * g.scale, (g.activityLine - g.statusSize()) * .5f);
                control->addChild(std::move(chevron));
                control->setZIndex(2);
                addRowPaint(*slot.content, std::move(control));
            } else {
                chevron->setPosition(left, center - g.statusSize() * .5f);
                slot.content->addChild(std::move(chevron));
            }
        }
        float separatorY = 0;
        if (row.day) {
            const auto &date = row.dateLabel;
            const float fontSize = 12 * g.scale;
            const float width = std::min(row.dateWidth,
                                         std::max(1.f, 2 * c.width - view.width() - 8 * g.scale));
            const float height = row.dateHeight;
            auto chip = std::make_unique<InputArea>();
            chip->setPosition((view.width() - width) * .5f, (g.day - height) * .5f);
            chip->setSize(width, height);
            chip->setPassiveTouchPress(true);
            chip->setFocusOnPointerPress(false);
            chip->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT, BTN_RIGHT}));
            chip->setTooltip(date);
            slot.roleRects.emplace_back(rectangle(*chip, 0, 0, width, height,
                                                  themeSurfaceColor("surface_container_high"),
                                                  g.cornerRadius),
                                        "surface_container_high");
            auto *day =
                label(*chip, date, 8 * g.scale, 4 * g.scale, std::max(1.f, width - 16 * g.scale),
                      fontSize,
                      themePairedForeground(over(themeConversationBackdrop(),
                                                 themeSurfaceColor("surface_container_high")),
                                            themeForegroundColor("on_surface_variant")),
                      g.dateStyle);
            day->setMinWidth(std::max(1.f, width - 16 * g.scale));
            day->setTextAlign(TextAlign::Center);
            day->setEllipsize(TextEllipsize::End);
            day->setHitTestVisible(false);
            slot.decorations->addChild(std::move(chip));
            separatorY += g.day;
        }
        if (row.unread) {
            slot.roleRects.emplace_back(
                rectangle(*slot.decorations, 0, separatorY + g.unread - 5 * g.scale, c.width,
                          g.scale, withAlpha(themeForegroundColor("primary"), .5f)),
                "primary");
            label(
                *slot.decorations, "New messages", 12 * g.scale, separatorY + 3 * g.scale,
                c.width - 24 * g.scale, g.controlFont,
                themePairedForeground(themeConversationBackdrop(), themeForegroundColor("primary")),
                themeMessageFont());
        }
        const float x = surfaceX + padding + row.prefixWidth;
        slot.bodyX = x;
        float y = top + (notice ? g.activityPaddingY() : g.paddingY(entry.presence));
        const bool emote = entry.action && !entry.presence;
        const bool stackedEmote = emote && g.channel && !g.inlineChannel;
        const bool stacked = !emote && g.stackedPrefix(row.grouped, entry.presence);
        const float clusterEnd = surfaceX + padding + row.authorWidth;
        if (!collapsed && g.bubbles && g.avatars && !row.grouped && !entry.presence)
            avatar(renderer, slot, entry,
                   g.tight ? x - row.emotePrefix
                   : entry.own && !entry.action
                       ? c.width - metrics.inset * g.scale - metrics.avatarSize * g.scale
                       : g.leftInset(false),
                   entry.action ? top + (g.tight ? g.paddingY(false) : 0)
                                : y + row.authorCenter - metrics.avatarSize * g.scale * .5f,
                   metrics.avatarSize * g.scale);
        if (!collapsed && ((g.channel && !entry.presence) || (entry.presence && row.showClock))) {
            auto prefix = [&](std::string text, float left, float width, bool nick) {
                auto hit = std::make_unique<InputArea>();
                auto *area = hit.get();
                area->setPassiveTouchPress(true);
                area->setFocusOnPointerPress(false);
                area->setPosition(left, row.prefixBaseline - row.prefixAscent);
                area->setSize(std::max(1.f, width), row.prefixHeight);
                area->setClipChildren(true);
                area->setTooltip(nick ? entry.nick : entry.time);
                if (nick) {
                    area->setFocusable(true);
                    area->setTabFocusKey(slot.actionFocusKey("nick", entry.nick));
                    area->setOnClick([this, buffer = active, nick = entry.nick,
                                      identity = row.focusIdentity](const auto &pointer) {
                        nickMenu(buffer, nick, pointer, identity);
                    });
                    area->setOnKeyDown([this, buffer = active, nick = entry.nick,
                                        identity = row.focusIdentity](const auto &key) {
                        if (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_space ||
                            contextKey(key)) {
                            nickMenu(buffer, nick, {}, identity);
                        }
                    });
                    const float avatarSize = g.compactAvatarSize();
                    const float avatarInset = g.compactAvatarInset();
                    const bool ownPill = g.ownNickPill(entry);
                    const float chipPadding = ownPill ? g.chipPadding() : 0;
                    const float available = width - avatarInset - 2 * chipPadding - friendExtent;
                    const float marker = emote ? g.actionMarkerWidth(available) : 0;
                    const float textLimit = std::max(1.f, available - marker);
                    const float nickSize = emote ? g.font : g.metadataFont;
                    const auto actorFont = messagePrefixFont(emote);
                    const float textWidth =
                        stacked
                            ? textLimit
                            : std::min(
                                  textLimit,
                                  std::ceil(renderer.measureText(text, nickSize, actorFont).width));
                    const float chipWidth = textWidth + 2 * chipPadding + friendExtent;
                    const float clusterWidth = avatarInset + marker + chipWidth;
                    const float clusterX =
                        g.inlineChannel ? std::max(0.f, width - clusterWidth) : 0;
                    const float nameX = clusterX + avatarInset + marker;
                    if (ownPill) {
                        const float chipHeight =
                            std::min(row.prefixHeight, g.metadataHeader + 2 * g.chipPaddingY());
                        slot.nickChip = rectangle(
                            *area, nameX, (row.prefixHeight - chipHeight) * .5f, chipWidth,
                            chipHeight, themeForegroundColor("primary"), g.cornerRadius);
                    }
                    const auto ink = [&] {
                        if (ownPill)
                            return std::array<Color, 2>{};
                        if (stacked && entry.own) {
                            const auto accent = themeForegroundColor("primary");
                            return std::array{themePairedForeground(row.backdrop[0], accent),
                                              themePairedForeground(row.backdrop[1], accent)};
                        }
                        return senderInk(entry);
                    }();
                    if (marker > 0)
                        slot.actionMarker = renderActionMarker(renderer, *area, nameX - marker,
                                                               row.prefixHeight * .5f,
                                                               g.actionMarkerSize(), ink[0]);
                    auto *name = label(
                        *area, text, nameX + chipPadding, 0, textWidth, nickSize,
                        ownPill ? themeForegroundColor("on_primary") : ink[0], actorFont);
                    name->setMinWidth(textWidth);
                    name->setTextAlign(g.inlineChannel ? TextAlign::End : TextAlign::Start);
                    name->measure(renderer);
                    if (ownPill) {
                        name->setBaselineMode(LabelBaselineMode::InkCentered);
                        name->measure(renderer);
                    }
                    name->setPosition(nameX + chipPadding,
                                      ownPill ? (row.prefixHeight - name->height()) * .5f
                                              : row.prefixAscent - name->baselineOffset());
                    if (avatarSize > 0 && stacked) {
                        avatar(renderer, slot, entry, left,
                               area->y() + g.stackedAvatarY(row.prefixHeight), avatarSize);
                    } else if (avatarSize > 0) {
                        const auto ink =
                            renderer.measureText(text, nickSize, actorFont, textLimit, 1);
                        const float center =
                            ownPill ? row.prefixHeight * .5f
                                    : row.prefixAscent + (ink.inkTop + ink.inkBottom) * .5f;
                        avatar(renderer, slot, entry, left + clusterX,
                               area->y() + center - avatarSize * .5f, avatarSize);
                    }
                    name->setHitTestVisible(false);
                    if (row.friendAuthor)
                        slot.friendBadge = friendGlyph(
                            *area, nameX + chipPadding + textWidth + 4 * g.scale,
                            (row.prefixHeight - 14 * g.scale) * .5f, 14 * g.scale,
                            ownPill ? themeForegroundColor("on_primary")
                                    : nickColor(model, entry.nick, sourceServer(buffer, entry)));
                    if (ownPill)
                        slot.nickChipText = name;
                    else
                        rememberSender(name, ink);
                } else {
                    area->setAcceptedButtons(0);
                    auto node = std::make_unique<TextNode>();
                    slot.channelTime = node.get();
                    node->setText(std::move(text));
                    node->setFontSize(notice ? g.activityClockFont() : g.timeFont);
                    setTextFont(*node, g.timeStyle);
                    node->setMaxWidth(std::max(1.f, width));
                    node->setMaxLines(1);
                    node->setEllipsize(TextEllipsize::End);
                    node->setPosition(0, row.prefixAscent);
                    node->setSize(std::max(1.f, width), row.prefixHeight);
                    node->setHitTestVisible(false);
                    area->addChild(std::move(node));
                }
                slot.content->addChild(std::move(hit));
            };
            if (row.showClock && notice) {
                prefix(row.clockLabel, x + row.contentWidth + g.activityClockGap(),
                       g.activityClockWidth, false);
            } else if (row.showClock && !stacked)
                prefix(row.clockLabel, surfaceX + padding, g.timeGutter - 4 * g.scale, false);
            if (!stackedEmote && g.nickVisible(row.grouped, entry.presence))
                prefix(entry.nick, surfaceX + padding + (stacked ? 0 : g.timeGutter),
                       stacked ? row.authorWidth : g.nickGutter, true);
            if (row.showClock && stacked)
                prefix(row.clockLabel, clusterEnd + 8 * g.scale, row.clockWidth, false);
            if (stacked)
                y += row.prefixHeight + g.stackedHeaderGap();
        }
        if (g.dense() && !g.channel && !entry.presence && row.showClock)
            slot.labelInk.emplace_back(label(*slot.content, row.clockLabel, surfaceX, y,
                                             std::max(1.f, row.prefixWidth - 4 * g.scale),
                                             g.timeFont, row.metadataInk[0], g.timeStyle,
                                             entry.time),
                                       row.metadataInk);
        if (!collapsed && entry.action && !entry.presence && (g.bubbles || stackedEmote)) {
            const auto ink = senderInk(entry);
            if (stackedEmote && g.avatars)
                avatar(renderer, slot, entry, surfaceX + (row.showClock ? g.timeGutter : 0),
                       row.bodyOffset, g.compactAvatarSize());
            const float left = x - row.emotePrefix + g.authorAvatarInset();
            const float available = row.emotePrefix - g.authorAvatarInset() - friendExtent -
                                    8 * g.scale;
            const float marker = g.actionMarkerWidth(available);
            if (marker > 0)
                slot.actionMarker = renderActionMarker(renderer, *slot.content, left,
                                                       row.bodyOffset + g.bodyLine * .5f,
                                                       g.actionMarkerSize(), ink[0]);
            auto *name = label(*slot.content, entry.nick, left + marker, row.bodyOffset,
                               std::max(1.f, available - marker), g.font, ink[0],
                               messagePrefixFont(true), entry.nick);
            name->measure(renderer);
            name->setPosition(name->x(), row.prefixBaseline - name->baselineOffset());
            rememberSender(name, ink);
            if (row.friendAuthor)
                slot.friendBadge =
                    friendGlyph(*slot.content, x - 8 * g.scale - 14 * g.scale,
                                row.bodyOffset + (g.bodyLine - 14 * g.scale) * .5f, 14 * g.scale,
                                nickColor(model, entry.nick, sourceServer(buffer, entry)));
            name->setHitTestVisible(true);
            name->setFocusable(true);
            name->setTabFocusKey(slot.actionFocusKey("nick", entry.nick));
            name->setOnClick([this, buffer = active, nick = entry.nick,
                              identity = row.focusIdentity](const auto &pointer) {
                nickMenu(buffer, nick, pointer, identity);
            });
            name->setOnKeyDown([this, buffer = active, nick = entry.nick,
                                identity = row.focusIdentity](const auto &key) {
                if (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_space || contextKey(key))
                    nickMenu(buffer, nick, {}, identity);
            });
        }
        if (!collapsed && !row.grouped && g.bubbles && !entry.presence && !entry.action) {
            const auto &author = entry.nick;
            const auto ink = senderInk(entry);
            const float available = row.contentWidth - g.authorAvatarInset() - friendExtent;
            const float nameWidth = std::max(1.f, std::min(std::floor(available), row.authorWidth));
            const float authorX = entry.own ? x + row.contentWidth - nameWidth - friendExtent
                                            : x + g.authorAvatarInset();
            const float center = y + row.authorCenter;
            auto *name = label(*slot.content, author, authorX, center, nameWidth, g.metadataFont,
                               ink[0], g.nickStyle, author);
            if (available >= row.authorWidth)
                name->setMaxWidth(0);
            name->setMinWidth(nameWidth);
            name->setBaselineMode(LabelBaselineMode::InkCentered);
            name->measure(renderer);
            name->setPosition(authorX, center - name->height() * .5f);
            rememberSender(name, ink);
            if (row.friendAuthor)
                slot.friendBadge =
                    friendGlyph(*slot.content, authorX + nameWidth + 4 * g.scale,
                                center - 7 * g.scale, 14 * g.scale,
                                themePairedForeground(row.backdrop[0], ink[0]));
            name->setHitTestVisible(true);
            name->setFocusable(true);
            name->setTabFocusKey(slot.actionFocusKey("nick", entry.nick));
            name->setOnClick([this, buffer = active, nick = entry.nick,
                              identity = row.focusIdentity](const auto &pointer) {
                nickMenu(buffer, nick, pointer, identity);
            });
            name->setOnKeyDown([this, buffer = active, nick = entry.nick,
                                identity = row.focusIdentity](const auto &key) {
                if (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_space || contextKey(key)) {
                    nickMenu(buffer, nick, {}, identity);
                }
            });
            y += row.authorHeader;
        }
        if (sourceCaptionVisible(buffer)) {
            const auto *source = sourceContext(buffer, entry);
            std::string context;
            if (source) {
                context = slot.sourceCaption;
                if (buffer.kind != "mentions" || !entry.reactionActor.empty()) {
                    if (context == "Network")
                        context = source->server;
                    else if (context != source->server)
                        context += " (" + source->server + ")";
                }
                context += " / " + source->target;
            }
            if (!entry.reactionActor.empty())
                context = entry.reactionActor + " reacted " + entry.reactionEmoji + " · " + context;
            float contextX = x;
            float contextWidth = row.contentWidth;
            if (buffer.kind == "mentions" && entry.reactionActor.empty() &&
                !g.bubbles && readable(buffer, index)) {
                auto actorFont = themeMessageFont();
                actorFont.weight = FontWeight::Bold;
                const float actorWidth =
                    std::min(renderer.measureText(entry.nick, g.metadataFont, actorFont).width,
                             std::max(1.f, (row.contentWidth - friendExtent - 8 * g.scale) * .45f));
                const auto ink = senderInk(entry);
                auto *actor = label(*slot.content, entry.nick, x, y, actorWidth, g.metadataFont,
                                    ink[0], actorFont, entry.nick);
                actor->setHitTestVisible(true);
                actor->setFocusable(true);
                actor->setTabFocusKey(slot.actionFocusKey("original-actor", entry.sourceId));
                actor->setOnClick([this, bufferId = active, key = row.key](const auto &) {
                    openOriginal(bufferId, key);
                });
                actor->setOnKeyDown([this, bufferId = active, key = row.key](const auto &event) {
                    if (event.pressed && !event.preedit && !event.modifiers &&
                        (event.sym == XKB_KEY_Return || event.sym == XKB_KEY_space))
                        openOriginal(bufferId, key);
                });
                rememberSender(actor, ink);
                if (row.friendAuthor)
                    slot.friendBadge =
                        friendGlyph(*slot.content, x + actorWidth + 4 * g.scale,
                                    y + (g.metadataHeader - 14 * g.scale) * .5f, 14 * g.scale,
                                    nickColor(model, entry.nick, sourceServer(buffer, entry)));
                contextX += actorWidth + friendExtent + 8 * g.scale;
                contextWidth =
                    std::max(1.f, row.contentWidth - actorWidth - friendExtent - 8 * g.scale);
            }
            auto *origin = label(*slot.content, context, contextX, y, contextWidth, g.metadataFont,
                                 row.metadataInk[0], themeMessageFont(), context);
            slot.labelInk.emplace_back(origin, row.metadataInk);
            origin->setHitTestVisible(true);
            origin->setFocusable(readable(buffer, index));
            origin->setTabFocusKey(slot.actionFocusKey("original", entry.sourceId));
            origin->setOnClick([this, bufferId = active, key = row.key](const auto &) {
                openOriginal(bufferId, key);
            });
            origin->setOnKeyDown([this, bufferId = active, key = row.key](const auto &event) {
                if (event.pressed && !event.preedit && !event.modifiers &&
                    (event.sym == XKB_KEY_Return || event.sym == XKB_KEY_space))
                    openOriginal(bufferId, key);
            });
            y += g.metadataHeader;
        }
        if (row.quoteHeight > 0) {
            const float height = row.quoteHeight - 4 * g.scale;
            auto target = std::make_unique<InputArea>();
            auto *reference = target.get();
            reference->setPosition(x, y);
            reference->setSize(row.quoteWidth, height);
            reference->setClipChildren(true);
            reference->setPassiveTouchPress(true);
            reference->setFocusOnPointerPress(false);
            slot.content->addChild(std::move(target));
            auto *card = rectangle(*reference, 0, 0, row.quoteWidth, height,
                                   themeSurfaceColor("surface_container"), g.cornerRadius);
            slot.quoteCard = card;
            auto style = card->style();
            style.border = themeForegroundColor("outline_variant");
            style.borderWidth = g.scale;
            card->setStyle(style);
            slot.quoteRail = rectangle(*reference, 5 * g.scale, 6 * g.scale, 2 * g.scale,
                                       std::max(1.f, height - 12 * g.scale),
                                       withAlpha(row.quoteColor, .6f), g.scale);
            auto authorFont = themeMessageFont();
            authorFont.weight = FontWeight::Bold;
            const auto *parent = quotedMessage(buffer, entry);
            std::array<Color, 2> authorInk, excerptInk;
            for (size_t hover = 0; hover < authorInk.size(); ++hover) {
                const auto background = over(row.backdrop[hover], style.fill);
                authorInk[hover] = parent && quoteReadable(buffer, entry, *parent)
                                       ? nickTextColor(model, parent->nick,
                                                       sourceServer(buffer, entry), background)
                                       : themePairedForeground(background, row.quoteColor);
                excerptInk[hover] =
                    themePairedForeground(background, themeForegroundColor("on_surface_variant"));
            }
            auto *author = label(*reference, row.quoteAuthor, 12 * g.scale, 6 * g.scale,
                                 std::max(1.f, row.quoteWidth - 24 * g.scale), g.metadataFont,
                                 authorInk[0], authorFont);
            author->setUseMarkup(false);
            slot.quoteAuthor = author;
            auto *excerpt = label(*reference, row.quoteMarkup, 12 * g.scale,
                                  6 * g.scale + row.quoteAuthorHeight,
                                  std::max(1.f, row.quoteWidth - 24 * g.scale), g.metadataFont,
                                  excerptInk[0], themeMessageFont());
            excerpt->setUseMarkup(true);
            slot.quoteExcerpt = excerpt;
            excerpt->setMaxLines(2);
            author->setHitTestVisible(false);
            excerpt->setHitTestVisible(false);
            slot.labelInk.emplace_back(author, authorInk);
            slot.labelInk.emplace_back(excerpt, excerptInk);
            if (parent && quoteReadable(buffer, entry, *parent)) {
                reference->setHitTestVisible(true);
                reference->setFocusable(true);
                reference->setTabFocusKey(slot.actionFocusKey("reply", entry.reply));
                const auto jump = [this, bufferId = active, key = row.key] {
                    const auto found = model.buffers.find(bufferId);
                    const auto *entry = message(bufferId, key);
                    if (!entry || found == model.buffers.end() || !cache ||
                        !cache->keys.contains(key) || !readable(found->second, cache->keys.at(key)))
                        return;
                    const auto *parent = quotedMessage(found->second, *entry);
                    const auto *source = sourceContext(found->second, *entry);
                    if (source && parent && quoteReadable(found->second, *entry, *parent)) {
                        if (source->id == bufferId &&
                            resolve(found->second, parent->id) < found->second.messages.size())
                            jumpToSourceMessage(parent->id);
                        else
                            model.actions.push_back({"source-jump", source->id, parent->id, {}});
                    }
                };
                reference->setOnClick([jump](const auto &) { jump(); });
                reference->setOnKeyDown([jump](const auto &key) {
                    if (key.pressed && !key.preedit && !key.modifiers &&
                        (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_space))
                        jump();
                });
            }
        }
        auto body = std::make_unique<Node>();
        slot.body = body.get();
        body->setPosition(x, row.bodyOffset);
        body->setSize(row.contentWidth, row.bodyHeight);
        body->setForegroundBlurRadius(concealedFool(buffer, index) ? 10 * g.scale : 0);
        slot.content->addChild(std::move(body));
        size_t previousLink = absent;
        for (const auto &fragment : row.fragments) {
            if (row.urlReplaced)
                break;
            auto hit = std::make_unique<InputArea>();
            auto *area = hit.get();
            area->setPosition(fragment.x, fragment.y);
            area->setSize(std::max(1.f, fragment.width), fragment.height);
            area->setZIndex(2);
            area->setHitTestVisible(readable(buffer, index));
            if (fragment.url.empty() && fragment.nick.empty()) {
                // Hover owns the I-beam; presses still belong to the row's selection handlers.
                area->setAcceptedButtons(0);
                area->setCursorShape(cursorText);
            }
            if (!fragment.url.empty() || !fragment.nick.empty()) {
                const bool firstPiece = fragment.linkStart != previousLink;
                area->setFocusable(firstPiece);
                area->setTabStop(firstPiece);
                if (firstPiece)
                    area->setTabFocusKey(
                        slot.actionFocusKey("link", fragment.url, fragment.linkStart));
                previousLink = fragment.linkStart;
                area->setPassiveTouchPress(true);
                area->setFocusOnPointerPress(false);
                area->setTooltip(fragment.url);
                const auto identity = row.focusIdentity;
                std::weak_ptr<int> guard = alive;
                area->setOnPress([this, guard, identity, area](const auto &pointer) {
                    if (guard.expired())
                        return;
                    if (pointer.pressed) {
                        const auto slot =
                            std::find_if(slots.begin(), slots.end(), [identity](const Slot &entry) {
                                return entry.focusIdentity == identity;
                            });
                        if (slot != slots.end())
                            beginTextSelection(*slot, pointer, *area);
                    } else
                        finishTextSelection(identity);
                });
                area->setOnMotion([this, guard, area](const auto &pointer) {
                    if (!guard.expired())
                        moveTextSelection(*area, pointer);
                });
                area->setOnCancel([this, guard, identity] {
                    if (!guard.expired())
                        cancelTextDrag(identity);
                });
                area->setOnClick([this, identity, url = fragment.url](const auto &pointer) {
                    if (!consumeSelectionClick(identity))
                        launch(url, identity,
                               pointer.button != BTN_LEFT || !(pointer.modifiers & KeyMod::Ctrl));
                });
                area->setOnKeyDown([this, identity, url = fragment.url](const auto &key) {
                    if (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_space)
                        launch(url, identity);
                });
            }
            if (!fragment.nick.empty()) {
                area->setFocusable(true);
                area->setTabStop(true);
                area->setTabFocusKey(
                    slot.actionFocusKey("mention", fragment.nick, fragment.displayBegin));
                area->setOnClick([this, identity = row.focusIdentity,
                                  nick = fragment.nick](const auto &pointer) {
                    if (readableIdentity(identity) && !consumeSelectionClick(identity))
                        nickMenu(active, nick, pointer, identity);
                });
                area->setOnKeyDown([this, identity = row.focusIdentity,
                                    nick = fragment.nick](const auto &key) {
                    if (readableIdentity(identity) &&
                        (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_space || contextKey(key)))
                        nickMenu(active, nick, {}, identity);
                });
            }
            auto text = std::make_unique<TextNode>();
            text->setText(fragment.text);
            text->setUseMarkup(true);
            text->setFontSize(notice || folded ? g.activityFont : g.font);
            setTextFont(*text, fragment.font);
            text->setMaxLines(1);
            if (folded)
                text->setMaxWidth(fragment.width);
            text->setPosition(fragment.inset, fragment.baseline);
            text->setSize(fragment.width - 2 * fragment.inset, fragment.height);
            text->setHitTestVisible(false);
            slot.text.push_back({text.get(), fragment.color});
            area->addChild(std::move(text));
            slot.body->addChild(std::move(hit));
        }
        if (mediaController && row.previewHeight > 0 && rowReadable) {
            auto preview = std::make_unique<MediaPreviewCard>(*mediaController);
            slot.preview = preview.get();
            preview->setReadable([this](uint64_t identity) {
                const auto *buffer = current();
                const auto index = identityIndex(identity);
                return buffer && readableIdentity(identity) &&
                       !foolish(*buffer, buffer->messages[index]);
            });
            preview->setOpenLink([this](std::string url, uint64_t identity) {
                launch(std::move(url), identity, false);
            });
            preview->bind(row.focusIdentity, row.previewUrl, true, true,
                          sourceServer(buffer, entry));
            preview->setPosition(x, row.previewOffset);
            preview->setSize(row.contentWidth, row.previewHeight);
            preview->sync(renderer, row.contentWidth, g.scale);
            slot.content->addChild(std::move(preview));
        }
        for (const auto &reaction : row.reactions) {
            auto button = std::make_unique<Button>();
            button->inputArea()->setPassiveTouchPress(true);
            button->inputArea()->setFocusOnPointerPress(false);
            button->inputArea()->setTabFocusKey(slot.actionFocusKey("reaction", reaction.emoji));
            button->setText(reaction.label);
            setMessageButtonFont(*button, g.metadataFont);
            button->setVariant(ButtonVariant::Outline);
            button->setPosition(x + reaction.x, reaction.y + 3 * g.scale);
            button->setSize(reaction.width, g.reaction - 5 * g.scale);
            button->setControlHeight(g.reaction - 5 * g.scale);
            button->setRadius(
                std::min({g.cornerRadius, reaction.width * .5f, (g.reaction - 5 * g.scale) * .5f}));
            const bool enabled = referenceable(buffer, entry) &&
                                 reactionAllowed(model, buffer, entry, reaction.emoji);
            button->setEnabled(enabled);
            button->setTooltip(reaction.users +
                               (enabled ? "" : "\nThis reaction cannot be changed here."));
            button->setOnClick(
                [this, key = row.key, emoji = reaction.emoji] { react(active, key, emoji); });
            slot.reactions.push_back({button.get(), x + reaction.x, reaction.y + 3 * g.scale});
            addRowPaint(*slot.content, std::move(button));
        }
        if (g.bubbles && !entry.presence && row.showClock) {
            auto time = std::make_unique<TextNode>();
            slot.bubbleTime = time.get();
            time->setText(row.clockLabel);
            time->setFontSize(g.timeFont);
            setTextFont(*time, g.timeStyle);
            time->setMaxLines(0);
            time->setMaxWidth(row.clockWidth);
            time->setTextAlign(TextAlign::End);
            const float clockTop =
                row.footerStacked ? 0 : (row.footerHeight - row.clockHeight) * .5f;
            time->setPosition(x + row.contentWidth - row.footerWidth,
                              row.footerOffset + clockTop + row.footerAscent);
            time->setSize(row.clockWidth, row.clockHeight);
            time->setHitTestVisible(false);
            addRowPaint(*slot.content, std::move(time));
        }
        if (const auto *description = sendDescription(model, buffer, entry);
            description && g.conversation &&
            (g.bubbles || !row.grouped || outboxIndicator(entry))) {
            auto &mark = slot.mark;
            auto area = std::make_unique<InputArea>();
            mark.area = area.get();
            const bool failureBelow = g.failureBelow(entry, row.grouped);
            const bool gutter = !g.bubbles && !stacked && !failureBelow;
            const float size = gutter ? std::min(g.markSize(), x - 9 * g.scale) : g.markSize();
            const float extent = g.bubbles ? g.statusSize() : size;
            const float inset = (extent - size) * .5f;
            if (g.bubbles) {
                const float statusTop = row.footerStacked ? row.clockHeight + g.statusGap()
                                                          : (row.footerHeight - extent) * .5f;
                area->setPosition(x + row.contentWidth - extent, row.footerOffset + statusTop);
            } else if (failureBelow) {
                area->setPosition(x, row.contentEnd + g.footerGap() * .5f);
            } else if (stacked) {
                const float end = clusterEnd + (row.showClock ? row.clockWidth + 8 * g.scale : 0);
                const float markTop = std::clamp(row.prefixAscent + row.authorCenter - size * .5f,
                                                 0.f, row.prefixHeight - size);
                area->setPosition(end + g.statusGap(),
                                  row.prefixBaseline - row.prefixAscent + markTop);
            } else {
                const float line = row.lines.empty() ? g.bodyLine : row.lines.front().height;
                area->setPosition(std::min(4 * g.scale, x - 8 * g.scale - size),
                                  row.bodyOffset + (line - size) * .5f);
            }
            area->setSize(extent, extent);
            area->setAcceptedButtons(0);
            area->setFocusOnPointerPress(false);
            area->setTooltip(description);
            mark.clip = area->addChild(std::make_unique<Node>());
            mark.clip->setPosition(inset, inset);
            mark.clip->setSize(.73f * size, size);
            mark.clip->setClipChildren(true);
            mark.clip->setHitTestVisible(false);
            mark.arc = rectangle(*mark.clip, 0, 0, size, size, {}, size * .5f);
            for (size_t i = 0; i < mark.ink.size(); ++i) {
                if (i && (gutter || row.backdrop[0] == row.backdrop[1])) {
                    mark.ink[i] = mark.ink[0];
                    continue;
                }
                const auto backdrop = row.backdrop[i];
                const auto muted = row.metadataInk[i];
                const float base = relativeLuminance(backdrop);
                mark.ink[i] = muted;
                for (float alpha = .78f; alpha < 1; alpha += .06f) {
                    const float l = relativeLuminance(lerpColor(backdrop, muted, alpha));
                    if (std::max(l, base) + .05f >= 3 * (std::min(l, base) + .05f)) {
                        mark.ink[i] = withAlpha(muted, alpha);
                        break;
                    }
                }
            }
            const float s = size / 12;
            const float radius = size * .065f;
            const auto arm = [&](float x, float y, float angle) {
                auto *stroke = rectangle(*area, inset + x * s - radius, inset + y * s - radius, 0,
                                         2 * radius, {});
                stroke->setTransformOrigin(radius, radius);
                stroke->setRotation(angle);
                return stroke;
            };
            mark.shortArm = arm(3, 6, std::numbers::pi_v<float> / 4);
            mark.longArm = arm(5, 8, -std::numbers::pi_v<float> / 4);
            if (outboxIndicator(entry)) {
                auto spinner = std::make_unique<Spinner>();
                mark.spinner = spinner.get();
                spinner->setPosition(inset, inset);
                spinner->setSpinnerSize(size);
                spinner->setThickness(1.3f * g.scale);
                spinner->setHitTestVisible(false);
                area->addChild(std::move(spinner));
                auto error = std::make_unique<Glyph>();
                mark.error = error.get();
                error->setPosition(inset, inset);
                error->setSize(size, size);
                error->setGlyph("alert-circle");
                error->setGlyphSize(size);
                error->setHitTestVisible(false);
                area->addChild(std::move(error));
                if (outboxFailure(entry)) {
                    area->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT, BTN_RIGHT}));
                    area->setFocusable(true);
                    area->setTabStop(true);
                    area->setPassiveTouchPress(true);
                    area->setCursorShape(cursorPointer);
                    area->setTabFocusKey(slot.actionFocusKey("failed-send", entry.id));
                    const auto open = [this, anchor = area.get(), bufferId = active, key = row.key](
                                          std::optional<InputArea::PointerData> pointer) {
                        menu(*anchor, bufferId, key, pointer);
                    };
                    area->setOnClick([open](const auto &pointer) { open(pointer); });
                    area->setOnKeyDown([open](const auto &key) {
                        if (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_space ||
                            contextKey(key))
                            open({});
                    });
                }
            }
            if (focusRebound && !entry.label.empty() && row.entranceStarted >= 0 &&
                std::ranges::binary_search(c.arrivals, index))
                mark.status = SendStatus::Queued;
            addRowPaint(*slot.content, std::move(area));
        }
        if (!readable(buffer, index)) {
            const auto disable = [](auto &&self, Node &node) -> void {
                node.setHitTestVisible(false);
                if (auto *input = dynamic_cast<InputArea *>(&node)) {
                    input->setFocusable(false);
                    input->setExcludeSubtreeFromTabOrder(true);
                    input->setTooltip("");
                }
                for (const auto &child : node.children())
                    self(self, *child);
            };
            disable(disable, *slot.content);
        }
    }

    void setEntranceHitTesting(Slot &slot, bool enabled) {
        if (slot.area->hitTestVisible() != enabled) {
            slot.area->setHitTestVisible(enabled);
            if (enabled)
                slot.area->setExcludeSubtreeFromTabOrder(false);
            if (dispatcher)
                dispatcher->syncPointerHover();
        }
    }

    void applySendPose(Slot &slot, const Row &row, const Geometry &g, const LayoutRect &viewport,
                       fx::SendSettle pose) {
        const bool bubble = slot.material->visible();
        const auto &surface = *slot.material;
        const float x = surface.x(), y = surface.y();
        const float end = x + (bubble ? surface.width() : row.selectionWidth);
        const float base = y + surface.height();
        const float originX = bubble ? end : slot.bodyX;
        const float originY = base;
        float clipLeft, clipTop, clipRight, clipBottom;
        Node::mapFromScene(slot.content, viewport.x, viewport.y, clipLeft, clipTop);
        Node::mapFromScene(slot.content, viewport.x + viewport.width, viewport.y + viewport.height,
                           clipRight, clipBottom);
        const float roomX =
            bubble ? x - std::max(0.f, clipLeft) : std::min(slot.content->width(), clipRight) - end;
        const float roomY = std::min(slot.content->height(), clipBottom) - base;
        const float dx = (bubble ? -1.f : 1.f) * pose.x.offset(roomX, g.scale);
        const float dy = pose.y.offset(roomY, g.scale);
        if (pose.scale != 1) {
            slot.content->setTransformOrigin(originX, originY);
            slot.content->setScale(pose.scale);
        }
        slot.content->setPosition(dx, dy);
        slot.rowClip->setClipChildren(!g.bubbles || dx != 0 || dy != 0 || pose.scale != 1);
    }

    bool drawBreach(Slot &slot, const Row &row, const Geometry &g, const LayoutRect &viewport,
                    double age) {
        const auto &settings = model.settings;
        const float progress =
            fx::ionBreachProgress(age, settings.fx, settings.incomingDurationMs);
        if (progress >= 1 || !slot.body || row.lines.empty() || row.bodyHeight <= 0)
            return false;
        const auto &line = row.lines.front();
        const float s = g.scale;
        const bool full = settings.fx == FxLevel::Full;
        const bool bubble = slot.material->visible();
        const float left = slot.material->x(), top = slot.material->y();
        // Bubble-layout actions paint a dense surface, but their actor prefix is part
        // of the material width, not the text-only selection width.
        const float width = g.bubbles ? slot.material->width() : row.selectionWidth;
        const float height = slot.material->height();
        const float x = std::max(left, slot.bodyX - (bubble ? 12 : 7) * s);
        const float y = row.bodyOffset + line.top;
        const float gutter = slot.bodyX - x;
        const float originX = std::max(s, gutter * .5f), originY = line.height * .5f;
        const float w = std::min(left + width - x, originX + (full ? 144 : 74) * s);
        const float h = std::min({top + height - y, row.bodyHeight - line.top,
                                  bubble ? 48 * s : line.height});
        float sourceX, sourceY;
        Node::mapToScene(slot.content, x + originX, y + originY, sourceX, sourceY);
        if (w <= originX || h < originY || sourceX < viewport.x || sourceY < viewport.y ||
            sourceX >= viewport.x + viewport.width || sourceY >= viewport.y + viewport.height)
            return false;
        if (!slot.breach) {
            auto patch = std::make_unique<IonBreachNode>();
            slot.breach = patch.get();
            patch->setHitTestVisible(false);
            patch->setParticipatesInLayout(false);
            slot.body->insertChildAt(0, std::move(patch));
        }
        slot.breach->setPosition(x - slot.bodyX, line.top);
        slot.breach->setSize(w, h);
        slot.breach->setWave({left - x, top - y, width, height},
                             bubble ? themeBubbleRadius() * .75f : g.cornerRadius, originX,
                             originY, s, progress, full);
        return true;
    }

    void paintFuseCheck(Slot::FuseCheck &mark, const Buffer &buffer, const Message &entry,
                        bool highlighted, bool inViewport) {
        const auto status = entry.sendStatus;
        const auto *description = sendDescription(model, buffer, entry);
        if (!description)
            return;
        const auto &settings = model.settings;
        const bool full = settings.fx == FxLevel::Full;
        if (status != mark.status) {
            if (status == SendStatus::Sent && mark.status == SendStatus::Queued && !entry.history)
                mark.started = model.now;
            mark.status = status;
            mark.area->setTooltip(description);
        } else if (status == SendStatus::Waiting)
            mark.area->setTooltip(description);
        const bool queued = status == SendStatus::Queued || status == SendStatus::Waiting;
        const bool spin = mark.spinner && queued && inViewport && !settings.reducedMotion &&
                          settings.fx != FxLevel::Off;
        const bool failed = outboxFailure(entry);
        if (mark.spinner) {
            mark.spinner->setVisible(spin);
            if (spin) {
                mark.spinner->setColor(mark.ink[highlighted]);
                mark.spinner->start();
            } else
                mark.spinner->stop();
            mark.error->setVisible(failed);
            if (failed)
                mark.error->setColor(themeForegroundColor("error"));
        }
        if (queued || !inViewport || settings.reducedMotion || settings.fx == FxLevel::Off)
            mark.started = -1;
        const double duration = full ? .10 : .08;
        const float t = mark.started < 0 ? 1.f : float((model.now - mark.started) / duration);
        if (t >= 1)
            mark.started = -1;
        const float size = mark.arc->width(), s = size / 12;
        const auto ink = mark.ink[highlighted];
        mark.clip->setOpacity(queued && !spin ? 1 : 0);
        if (queued) {
            RoundedRectStyle arc{};
            arc.fillMode = FillMode::None;
            arc.radius = size * .5f;
            arc.border = ink;
            arc.borderWidth = .13f * size;
            mark.arc->setStyle(arc);
        }
        const float progress = queued || failed ? 0 : .08f + .92f * fx::smooth(t);
        const auto arm = [&](RectNode *stroke, float length, float amount, bool glint) {
            const float visible = std::clamp(amount, 0.f, 1.f);
            stroke->setFrameSize(stroke->height() + length * visible * s, stroke->height());
            stroke->setOpacity(visible > 0 ? 1 : 0);
            RoundedRectStyle style{};
            style.radius = stroke->height() * .5f;
            style.fill = ink;
            if (glint && full && t < 1) {
                const float p = fx::smooth(t);
                style.fillMode = FillMode::LinearGradient;
                style.gradientStops = {{{0, ink},
                                        {p * .8f, ink},
                                        {p, lerpColor(ink, withAlpha(ink, 1), 4 * p * (1 - p))},
                                        {1, ink}}};
            }
            stroke->setStyle(style);
        };
        arm(mark.shortArm, 2 * std::numbers::sqrt2_v<float>, progress * 3, false);
        arm(mark.longArm, 4 * std::numbers::sqrt2_v<float>, (progress * 3 - 1) * .5f, true);
    }

    void cancelEntrance(Slot &slot) {
        setEntranceHitTesting(slot, true);
        slot.mark.status = SendStatus::None;
        slot.mark.started = -1;
        if (slot.breach)
            slot.breach->setVisible(false);
        if (slot.mark.spinner)
            slot.mark.spinner->stop();
        if (slot.focusIdentity == breachRow)
            breachRow = 0;
        if (cache && slot.buffer == active && slot.index < cache->rows.size() &&
            cache->rows[slot.index].focusIdentity == slot.focusIdentity)
            cache->rows[slot.index].entranceStarted = -1;
        if (slot.content) {
            slot.content->setPosition(0, 0);
            slot.content->setScale(1);
            slot.content->setOpacity(1);
        }
    }
    void excludeRows() {
        for (auto &slot : slots) {
            if (!slot.area->excludeSubtreeFromTabOrder() || slot.area->pressed() || slot.clickArmed)
                cancelMessagePresses(*slot.area);
            cancelEntrance(slot);
            slot.area->setExcludeSubtreeFromTabOrder(true);
            slot.focusRing->setVisible(false);
        }
    }
    void visuals() {
        if (!cache || !view.visible() || view.width() <= 0 || view.height() <= 0) {
            excludeRows();
            return;
        }
        auto *buffer = current();
        if (!buffer)
            return;
        const auto viewport = viewportBounds();
        if (!viewport) {
            excludeRows();
            return;
        }
        const float left = viewport->x, top = viewport->y;
        const float right = viewport->x + viewport->width;
        const float bottom = viewport->y + viewport->height;
        fxViewport(left, top, right - left, bottom - top);
        const auto textRange = orderedTextRange();
        bool breachVisible = false;
        for (auto &slot : slots) {
            if (!slot.area->visible() || slot.index >= buffer->messages.size() || !slot.material ||
                slot.key != ui_logic::messageKey(buffer->messages[slot.index])) {
                cancelEntrance(slot);
                continue;
            }
            const auto &entry = buffer->messages[slot.index];
            const auto &g = cache->geometry;
            auto &row = cache->rows[slot.index];
            const bool folded = row.foolFold && !row.activityExpanded;
            const float opacity = row.display == FoolDisplay::Dimmed ? .38f : 1.f;
            slot.content->setPosition(0, 0);
            slot.content->setScale(1);
            const auto owns = [&](const Node *node) {
                for (; node; node = node->parent())
                    if (node == slot.area)
                        return true;
                return false;
            };
            const bool selected = keys->focused() && selectedIdentity == slot.focusIdentity;
            const bool sourceJump = sourceJumpIdentity && sourceJumpIdentity == slot.focusIdentity;
            const bool interacting = (dispatcher && (owns(dispatcher->capturedArea()) ||
                                                     owns(dispatcher->pendingTouchPressArea()) ||
                                                     owns(dispatcher->focusedArea()))) ||
                                     selected || sourceJump ||
                                     (textDrag.armed && textDrag.owner == slot.focusIdentity);
            float finalLeft, finalTop, finalRight, finalBottom;
            Node::transformedBounds(slot.material, finalLeft, finalTop, finalRight, finalBottom);
            const bool destinationVisible =
                finalRight > left && finalLeft < right && finalBottom > top && finalTop < bottom;
            const bool enabled = row.entranceStarted >= 0 && !interacting && destinationVisible &&
                                 !foolish(*buffer, entry) && !model.settings.reducedMotion &&
                                 model.settings.fx != FxLevel::Off;
            const double age = model.now - row.entranceStarted;
            const auto entrance = fx::incomingEntrance(
                age, enabled && !entry.own, model.settings.incomingMotion,
                model.settings.incomingReveal, model.settings.incomingDurationMs);
            const bool sending = enabled && entry.own && !entry.deleted && pane.following &&
                                 (!entry.handoff || readEligible) && effectivelyVisible();
            const auto send =
                sending ? fx::sendSettle(age, model.settings.fx, model.settings.sendMotion,
                                         model.settings.sendReveal)
                        : fx::SendSettle{};
            const bool ion = !entry.own && model.settings.incomingMotion == SendMotion::IonBreach;
            const bool drawsBreach =
                ion && breachRow == row.focusIdentity && enabled && readEligible && pane.following &&
                entry.liveChat && !entry.deleted && !entry.pending && !entry.history &&
                !entry.presence && !slot.area->pressed() && !autoscrolling && !popupOwned &&
                !(textRange && slot.index >= textRange->first && slot.index <= textRange->last) &&
                drawBreach(slot, row, g, *viewport, age);
            if (slot.breach)
                slot.breach->setVisible(drawsBreach);
            breachVisible |= drawsBreach;
            const bool sendMoves = send.moving();
            if (!entrance.active && !drawsBreach && !sendMoves && send.tint == 0)
                row.entranceStarted = -1;

            if (entry.own) {
                if (sendMoves)
                    applySendPose(slot, row, g, *viewport, send);
                else
                    slot.rowClip->setClipChildren(!g.bubbles);
            } else {
                slot.content->setPosition(entrance.x, entrance.y);
                float originX = slot.material->x() + slot.material->width() * .5f;
                if (entrance.active && !g.bubbles &&
                    model.settings.incomingMotion == SendMotion::Pop) {
                    // Scale from the reading start, not the center of a wide history row.
                    const auto *nick = slot.leadingNick;
                    originX = nick ? nick->parent()->x() + nick->x() : slot.material->x();
                }
                const float originY = slot.material->y() + slot.material->height() * .5f;
                slot.content->setTransformOrigin(originX, originY);
                slot.content->setScale(entrance.scale);
            }
            slot.content->setOpacity(opacity * entrance.reveal);
            setEntranceHitTesting(slot, g.bubbles || ion || !entrance.active);
            const bool hovered =
                dispatcher ? owns(dispatcher->hoveredArea()) : slot.area->hovered();
            const bool highlighted = hovered || (selected && !sourceJump);
            paintTextSelection(slot, textRange, top, bottom, highlighted);
            const auto normal = row.bodyInk[highlighted];
            if (slot.preview)
                slot.preview->setBackdrop(row.backdrop[highlighted]);
            for (const auto &text : slot.text)
                text.node->setColor(text.color[highlighted].value_or(normal));
            for (auto &[label, ink] : slot.labelInk)
                label->setColor(ink[highlighted]);
            if (slot.actionMarker)
                slot.actionMarker->setTint(slot.leadingNick->color());
            if (slot.nickChip) {
                const auto color = themeForegroundColor("primary");
                auto style = slot.nickChip->style();
                style.fill = color;
                slot.nickChip->setStyle(style);
                slot.nickChipText->setColor(
                    themePairedForeground(color, themeForegroundColor("on_primary")));
            }
            if (slot.friendBadge)
                slot.friendBadge->setColor(
                    slot.nickChip ? slot.nickChipText->color()
                    : g.bubbles && !entry.action
                        ? themePairedForeground(row.backdrop[highlighted], slot.leadingNick->color())
                        : nickColor(model, entry.nick, sourceServer(*buffer, entry)));
            if (slot.avatarInitial)
                slot.avatarInitial->setColor(
                    nickColor(model, entry.nick, sourceServer(*buffer, entry)));
            if (slot.channelTime)
                slot.channelTime->setColor(row.metadataInk[highlighted]);
            if (slot.bubbleTime)
                slot.bubbleTime->setColor(row.metadataInk[highlighted]);
            float bounce = 0;
            const auto reactionAt = cache->reactionTimes.find(entry.id);
            if (!model.settings.reducedMotion && model.settings.fx != FxLevel::Off &&
                reactionAt != cache->reactionTimes.end())
                bounce =
                    -4 * g.scale *
                    std::sin(std::clamp(float((model.now - reactionAt->second) / .25), 0.f, 1.f) *
                             3.14159265f);
            for (const auto &reaction : slot.reactions)
                reaction.button->setPosition(reaction.x, reaction.y + bounce);
            if (slot.avatarBackground) {
                auto style = slot.avatarBackground->style();
                style.fill =
                    slot.avatarSprite
                        ? themeSurfaceColor("surface_container_high")
                        : themeSurfaceFill(brighten(
                              nickColor(model, entry.nick, sourceServer(*buffer, entry)), .18f));
                slot.avatarBackground->setStyle(style);
            }
            for (const auto &[rectangle, role] : slot.roleRects) {
                auto style = rectangle->style();
                style.fill = role == "surface_container_high"
                                 ? themeSurfaceColor(role)
                                 : withAlpha(themeForegroundColor(role), style.fill.a);
                rectangle->setStyle(style);
            }
            const float contentWidth =
                g.bubbles || entry.presence ? slot.material->width() : row.selectionWidth;
            const float padding = 3 * g.scale;
            const float highlightX = std::max(0.f, slot.material->x() - padding);
            const float highlightY = std::max(0.f, slot.material->y() - padding);
            const float highlightWidth =
                std::max(0.f, std::min(cache->width, slot.material->x() + contentWidth + padding) -
                                  highlightX);
            const float highlightHeight =
                std::max(0.f, std::min(slot.area->height(),
                                       slot.material->y() + slot.material->height() + padding) -
                                  highlightY);
            const float highlightRadius = std::min(
                {slot.material->visible() ? themeBubbleRadius() * .75f + padding : 6 * g.scale,
                 highlightWidth * .5f, highlightHeight * .5f});
            const auto tint = [&](Color fill) {
                if (send.tint <= 0)
                    return fill;
                const auto accent = themeForegroundColor("secondary_container");
                return fill.a > 0 || !slot.dense
                           ? withAlpha(lerpColor(fill, accent, send.tint), fill.a)
                           : withAlpha(accent, .42f * send.tint);
            };
            if (slot.dense) {
                slot.dense->setVisible(
                    folded ? highlighted
                           : typedActivity(entry) ||
                                 (!entry.presence && (g.dense() || entry.action || highlighted)));
                slot.dense->setPosition(highlighted ? highlightX : slot.material->x(),
                                        highlighted ? highlightY : slot.material->y());
                slot.dense->setSize(highlighted ? highlightWidth : contentWidth,
                                    highlighted ? highlightHeight : slot.material->height());
                RoundedRectStyle denseStyle{};
                denseStyle.fill = tint(denseBackground(entry, highlighted));
                denseStyle.radius = highlighted
                                        ? highlightRadius
                                        : std::min({g.cornerRadius, slot.dense->width() * .5f,
                                                    slot.dense->height() * .5f});
                slot.dense->setStyle(denseStyle);
            } else {
                slot.material->setMessage(
                    tint(themeSurfaceFill(themeMessageBackground(entry.own, false, highlighted))),
                    highlighted);
            }
            slot.material->sync();
            float l, t, r, b;
            Node::transformedBounds(slot.material, l, t, r, b);
            l = std::max(l, left);
            t = std::max(t, top);
            r = std::min(r, right);
            b = std::min(b, bottom);
            const bool inViewport = r > l && b > t;
            if (!inViewport && !slot.area->excludeSubtreeFromTabOrder() &&
                !(textDrag.armed && textDrag.owner == slot.focusIdentity))
                cancelMessagePresses(*slot.area);
            slot.area->setExcludeSubtreeFromTabOrder(!inViewport || !slot.area->hitTestVisible());
            if (slot.mark.area)
                paintFuseCheck(slot.mark, *buffer, entry, highlighted, inViewport);
            const bool focused = inViewport && (nativeFocus(*slot.area) || sourceJump);
            slot.focusRing->setVisible(focused);
            if (focused) {
                slot.focusRing->setPosition(highlightX, highlightY);
                slot.focusRing->setSize(highlightWidth, highlightHeight);
                RoundedRectStyle style{};
                style.fill = withAlpha(themeColor("secondary"), 0);
                style.border = themeForegroundColor("secondary");
                style.borderWidth = std::min({g.scale, highlightWidth, highlightHeight});
                style.radius = highlightRadius;
                slot.focusRing->setStyle(style);
            }
            if (r > l && b > t)
                fxAnchor(buffer->server, buffer->target, entry.id, l, t, r - l, b - t);
        }
        if (!breachVisible)
            breachRow = 0;
    }

    void beforeBufferRename(std::string_view oldId, std::string_view newId) {
        if (!cache || active != pane.buffer || (active != oldId && active != newId))
            return;
        const auto buffer = model.buffers.find(active);
        if (buffer == model.buffers.end())
            return;
        cache->following = pane.following;
        const float oldScroll = cache->scroll;
        reconcileBuffer(*cache, buffer->second, true);
        cache->unseen = pane.unseen;
        // Storage may reject the rename; observation alone must not interrupt native scrolling.
        if (cache->scroll != oldScroll)
            switched = true;
    }
    void remapBuffer(std::string_view oldId, std::string_view newId) {
        resetScrollbar();
        cancelAutoscroll();
        for (auto &slot : slots)
            cancelEntrance(slot);
        closePopup();
        if (oldId == newId)
            return;
        const std::string oldKey(oldId), newKey(newId);
        const bool sourceActive = active == oldId;
        const bool affected = sourceActive || active == newId;
        if (cache && affected) {
            if (!switched)
                cache->scroll = scroll->scrollOffset();
            cache->following = pane.following;
            cache->unseen = pane.unseen;
        }
        const auto source = caches.find(oldKey);
        if (source != caches.end()) {
            // The pane displaying either side retains its own viewport. Inactive
            // collisions keep the destination; a lone source cache moves intact.
            if (sourceActive || !caches.contains(newKey)) {
                auto retained = caches.extract(source);
                if (const auto discarded = caches.find(newKey); discarded != caches.end())
                    retireMedia(discarded->second);
                caches.erase(newKey);
                retained.key() = newKey;
                caches.insert(std::move(retained));
            } else {
                retireMedia(source->second);
                caches.erase(source);
            }
        }
        if (sourceActive)
            active = newKey;
        // Always repair this pointer, including active-destination collisions.
        const auto currentCache = caches.find(active);
        cache = currentCache == caches.end() ? nullptr : &currentCache->second;
        const auto retained = caches.find(newKey);
        if (retained != caches.end()) {
            auto &baseline = retained->second;
            baseline.messagesRevision.reset();
            if (const auto merged = model.buffers.find(newKey); merged != model.buffers.end()) {
                // Imports already existed at the merge boundary; a later append must not
                // reclassify them as arrivals. Reuse the keyed bridge without shaping.
                reconcileBuffer(baseline, merged->second, false);
                if (affected)
                    switched = true;
            }
        }
        if (selectedText && selectedText->buffer == oldId)
            selectedText->buffer = newKey;
        const std::string oldPrefix = std::to_string(oldKey.size()) + ":" + oldKey;
        const std::string newPrefix = std::to_string(newKey.size()) + ":" + newKey;
        if (actionFocus)
            for (auto *key : {&actionFocus->key, &actionFocus->fallbackKey})
                if (*key)
                    if (auto remapped = remappedMessageFocusKey(**key, oldPrefix, newPrefix))
                        *key = std::move(*remapped);
        if (focusRevealTarget)
            if (auto remapped = remappedMessageFocusKey(*focusRevealTarget, oldPrefix, newPrefix))
                focusRevealTarget = std::move(*remapped);
        // Keep live keys usable by modal return before the anchored rebuild runs.
        for (auto &slot : slots) {
            if (slot.buffer == oldId) {
                cancelMessagePresses(*slot.area);
                slot.buffer = newKey;
                remapMessageFocusKeys(*slot.area, oldPrefix, newPrefix);
            }
            if (slot.buffer == newId)
                slot.messagesRevision.reset();
        }
        if (affected)
            view.markLayoutDirty();
    }
    bool historyPending(const Buffer &buffer) const {
        return buffer.loading ||
               std::any_of(model.actions.begin(), model.actions.end(), [&](const auto &action) {
                   return action.buffer == buffer.id &&
                          (action.type == "history" || action.type == "history-gap");
               });
    }

    size_t rowFingerprint(const Buffer &buffer, size_t index, const Row &row,
                          bool friendAuthor) const {
        const auto &entry = buffer.messages[index];
        size_t result = signature(entry, index ? &buffer.messages[index - 1] : nullptr);
        result ^= size_t(row.showClock) << 17 | size_t(row.grouped) << 19;
        result ^= size_t(row.day) << 20;
        result ^= size_t(friendAuthor) << 18;
        if (row.activitySummary && !row.activityExpanded)
            result ^= std::hash<std::string>{}(row.activityLabel);
        if (entry.text.find('\x16') != std::string::npos)
            result ^= themeRevision();
        if (const auto *quoted = entry.reply.empty() ? nullptr : quotedMessage(buffer, entry)) {
            if (quoteReadable(buffer, entry, *quoted))
                result ^=
                    std::hash<std::string>{}(quoted->text) + std::hash<std::string>{}(quoted->nick);
            else
                result ^= size_t(quoted->deleted) << 10 | size_t(omitQuote(buffer, entry, quoted))
                                                              << 11;
        }
        return result;
    }

    std::string gapState(const Buffer &buffer) const {
        std::string result;
        for (const auto &gap : buffer.historyState.gaps)
            result += "|" + std::to_string(gap.id) + ":" + gap.newer.id + ":" +
                      gap.newer.time + ":" + std::to_string(gap.unavailable);
        return result;
    }

    bool layoutInputsChanged(const Buffer &buffer, const Renderer &renderer) {
        const auto &settings = model.settings;
        const auto &presentation = presentationBuffer(buffer);
        const bool hasGaps = !buffer.historyState.gaps.empty();
        uint64_t mentions = 0;
        if (buffer.unread > 0)
            if (const auto feed = model.buffers.find(GlobalMentionsBufferId);
                feed != model.buffers.end())
                mentions = feed->second.messagesRevision;
        const LayoutInputs next{themeRevision(),
                                renderer.textMetricsGeneration(),
                                mentions,
                                renderer.renderScale(),
                                themeScale(),
                                messageTextSize(settings, presentation),
                                messageLayout(settings, presentation),
                                effectivePresenceMode(settings, buffer.id, buffer.target),
                                settings.messageWrapColumns,
                                settings.chatAppearance,
                                settings.timestamps,
                                settings.avatars,
                                settings.foolUnread,
                                !settings.reducedMotion && settings.fx != FxLevel::Off,
                                hasGaps && historyReady(model, buffer),
                                (hasGaps || cache->historyDemandActive) && historyPending(buffer)};
        auto gaps = gapState(buffer);
        const bool namesChanged = !std::ranges::equal(buffer.nicks, lastNickNames,
                                                     {}, &Nick::name);
        if (namesChanged) {
            lastNickNames.clear();
            lastNickNames.reserve(buffer.nicks.size());
            for (const auto &nick : buffer.nicks)
                lastNickNames.push_back(nick.name);
        }
        const bool changed =
            lastLayoutInputs != next || namesChanged || lastGapState != gaps ||
            lastNickColors != settings.nickColors || lastNickPalette != settings.nickPalette ||
            lastAvatarStyle != settings.avatarStyle || lastMessageFont != themeMessageFont();
        if (changed) {
            lastLayoutInputs = next;
            lastGapState = std::move(gaps);
            lastNickColors = settings.nickColors;
            lastNickPalette = settings.nickPalette;
            lastAvatarStyle = settings.avatarStyle;
            lastMessageFont = themeMessageFont();
        }
        return changed;
    }

    bool needsModelLayout(const Buffer &buffer) {
        const bool inputsChanged =
            !selectionRenderer || layoutInputsChanged(buffer, *selectionRenderer);
        const auto network = model.networks.find(buffer.server);
        const auto mapping = network == model.networks.end()
                                 ? std::string_view("rfc1459")
                                 : std::string_view(network->second.caseMapping);
        return inputsChanged || switched || cache->messagesRevision != buffer.messagesRevision ||
               cache->rows.size() != buffer.messages.size() ||
               cache->marker != buffer.readMarker || cache->unreadCount != buffer.unread ||
               cache->participationRevision != buffer.participationRevision ||
               cache->smartCaseMapping != mapping ||
               cache->foolPolicy != privacyPolicy(buffer) ||
               std::ranges::any_of(cache->materialized, [&](size_t index) {
                   const auto &row = cache->rows[index];
                   const bool isFriend =
                       friendAuthor(buffer, buffer.messages[index]) && readable(buffer, index);
                   return !row.measured || row.signature != rowFingerprint(buffer, index, row, isFriend);
               });
    }
    void sync() {
        retireDeletedMedia();
        std::erase_if(urlOpeners, [](pid_t process) {
            const auto result = waitpid(process, nullptr, WNOHANG);
            return result == process || (result < 0 && errno == ECHILD);
        });
        auto *buffer = current();
        if (game) {
            if (!buffer || active != pane.buffer || buffer->archived) {
                if (game->actionGame() && active != pane.buffer)
                    game->shelve();
                else
                    game->pause();
            } else
                game->sync(model.now, model.settings.reducedMotion);
        }
        if (active != pane.buffer || !cache) {
            breachRow = 0;
            lastBreachArrival = -1;
            resetScrollbar();
            resetTypingMotion();
            typingParticipants.clear();
            typingActive = false;
            cancelAutoscroll();
            for (auto &slot : slots)
                cancelEntrance(slot);
            closePopup();
            closeTypingList();
            actionFocus.reset();
            selectedIdentity = navigationRevealIdentity = 0;
            selectedIndexHint = absent;
            view.clearTextSelection();
            cancelFocusReveal();
            if (cache) {
                cache->historyDemandActive = false;
                cache->historyDemandKeys.clear();
                cache->scroll = scroll->scrollOffset();
                cache->following = pane.following;
                cache->unseen = pane.unseen;
                for (auto &row : cache->rows)
                    row.entranceStarted = -1;
            }
            active = pane.buffer;
            cache = &caches[active];
            cache->historyDemandActive = false;
            cache->historyDemandKeys.clear();
            for (auto &row : cache->rows)
                row.entranceStarted = -1;
            pane.following = cache->following;
            pane.unseen = cache->unseen;
            switched = true;
            jumpTarget.clear();
            for (auto &slot : slots) {
                if (slot.area->visible() || slot.area->pressed() || slot.clickArmed)
                    cancelMessagePresses(*slot.area);
                slot.area->setVisible(false);
            }
        }
        syncScrollbar();
        if (!buffer) {
            resetTypingMotion();
            typingParticipants.clear();
            typingActive = false;
            for (auto &slot : slots) {
                cancelEntrance(slot);
                if (slot.area->visible() || slot.area->pressed() || slot.clickArmed)
                    cancelMessagePresses(*slot.area);
                slot.area->setVisible(false);
            }
            history->setVisible(false);
            for (auto &control : gapButtons)
                control.button->setVisible(false);
            empty->setVisible(true);
            empty->setText("Select a conversation to see its messages.");
            setTextFont(*empty, themeMessageFont());
            typing->setVisible(false);
            if (mentionHost)
                mentionHost->setMentions({});
            showConversationAffordance(*unseen, false, model.settings);
            if (switched) {
                switched = false;
                view.markLayoutDirty();
            }
            return;
        }
        if (buffer->kind == "mentions" && !cache->initialized) {
            pane.following = false;
            cache->following = false;
            cache->scroll = 0;
        }
        if (effectsTick != model.now) {
            effectsTick = model.now;
            for (const auto &event : model.effects) {
                if (event.server != buffer->server || event.target != buffer->target)
                    continue;
                if (event.type == "reaction" || event.type == "redact")
                    closePopup();
                if (event.type == "redact")
                    clearTextSelection();
                if (event.type == "reaction" && !event.history && !event.id.empty())
                    cache->reactionTimes[event.id] = model.now;
            }
        }
        std::erase_if(cache->reactionTimes,
                      [this](const auto &entry) { return model.now - entry.second > .5; });
        if (pane.following && !focusRevealTarget && cache->pendingArrivals == 0)
            pane.unseen = 0;
        const auto *oldestLoaded = oldestHistoryMessage(*buffer);
        const bool localOlder = oldestLoaded && !buffer->historyState.oldest.id.empty() &&
                                buffer->historyState.oldest.id != oldestLoaded->id;
        history->setVisible(buffer->kind != "mentions" && buffer->kind != "search" &&
                            (!buffer->historyState.beginning || localOlder));
        history->setEnabled(history->visible() && !buffer->loading);
        history->setText(buffer->loading ? "Loading history…" : "Load older messages");
        empty->setVisible(buffer->messages.empty());
        empty->setText(buffer->loading           ? "Loading messages…"
                       : buffer->id == BookmarksBufferId ? "No saved bookmarks."
                       : buffer->kind == "search"   ? "No matching messages."
                       : buffer->kind == "mentions" ? "No matching activity."
                                                    : "No messages yet");
        size_t typerCount = 0;
        bool typersChanged = false;
        const auto eligibleTyper = [&](const auto &entry) {
            return model.settings.typingReceive && model.now - entry.second < 12 &&
                   !isFool(model, buffer->server, entry.first);
        };
        for (const auto &entry : buffer->typing)
            if (eligibleTyper(entry)) {
                if (typerCount >= typingParticipants.size() ||
                    typingParticipants[typerCount] != entry.first)
                    typersChanged = true;
                ++typerCount;
            }
        typingActive = typerCount > 0;
        const bool retainPaint =
            !typingActive && typingExpansion > 0 && model.settings.typingReceive &&
            std::none_of(typingParticipants.begin(), typingParticipants.end(),
                         [&](const auto &nick) { return isFool(model, buffer->server, nick); });
        typersChanged |= typerCount != typingParticipants.size();
        if (typersChanged && !retainPaint) {
            typingColorKey.clear();
            closeTypingList();
            typingShown = absent;
            typingParticipants.clear();
            typingParticipants.reserve(typerCount);
            for (const auto &entry : buffer->typing)
                if (eligibleTyper(entry))
                    typingParticipants.push_back(entry.first);
            for (size_t i = 0; i < typingNicks.size(); ++i)
                typingNicks[i]->setText(i < typingParticipants.size()
                                            ? typingParticipants[i] +
                                                  (i == 0 && typerCount > 1 ? "," : "")
                                            : "");
        }
        if (typingActive || typingExpansion > 0)
            for (size_t i = 0; i < typingDots.size(); ++i)
                if (typingDots[i])
                    typingDots[i]->setOpacity(
                        model.settings.reducedMotion || model.settings.fx == FxLevel::Off
                            ? .65f
                            : .35f + .65f * float((1 + std::sin(model.now * 2.1 - i * .9)) * .5));
        if (!typingActive)
            setTypingOverflowInteractive(false);
        if (typersChanged || needsModelLayout(*buffer))
            view.markLayoutDirty();
        else if (!view.layoutDirty()) {
            tickTextSelection();
            markRead(*buffer);
        }
        tickAutoscroll();
        if (std::exchange(scrollHoverPending, false) && dispatcher && !view.layoutDirty())
            dispatcher->syncPointerHover();
        visuals();
    }

    void layout(Renderer &renderer, bool allowFocusReveal = true) {
        selectionRenderer = &renderer;
        preparedScrollRange.reset();
        scrollHoverPending = false;
        arranging = true;
        auto *buffer = current();
        const float width = std::max(1.f, view.width());
        const bool readOnly = buffer && (buffer->kind == "mentions" || buffer->kind == "search");
        syncTypingMotion(!readOnly && effectivelyVisible());
        const float footerHeight =
            readOnly || !buffer ? 0
                                : typingIndicatorHeight(renderer, themeScale(),
                                                        messageTextSize(model.settings, *buffer));
        const float reserved = readOnly ? 0 : replyInset;
        const float height = std::max(1.f, view.height() - reserved);
        const float occlusion = 0;
        chatLayer->setSize(view.width(), view.height());
        scroll->setSize(width, height);
        if (!buffer || !cache) {
            setTextFont(*empty, themeMessageFont());
            cancelFocusReveal();
            canvas->setSize(width, height);
            empty->setPosition(12, 40);
            empty->setMaxWidth(std::max(1.f, width - 24));
            scroll->layout(renderer);
            arranging = false;
            return;
        }
        auto &c = *cache;
        if (focusRevealTarget && !focusScrollActivity && !navigationRevealIdentity &&
            jumpTarget.empty())
            cancelFocusReveal();
        const bool revealingFocus = allowFocusReveal && validFocusReveal();
        c.prepared.clear();
        const float oldScroll = switched || !allowFocusReveal ? c.scroll : scroll->scrollOffset();
        const size_t oldAnchor = c.heights.at(std::max(0., double(oldScroll - c.header)));
        std::string anchorKey;
        bool anchorMeasured = false;
        double oldBodyTop = 0, oldBodyHeight = 0, oldRowHeight = 0;
        std::optional<double> footerAnchor;
        if (!pane.following && jumpTarget.empty() && oldAnchor < c.rows.size()) {
            const auto &row = c.rows[oldAnchor];
            const double rowTop = c.header + c.heights.prefix(oldAnchor) + row.gapHeight;
            anchorKey = row.key;
            anchorMeasured = row.revision != 0;
            oldBodyTop = rowTop + (anchorMeasured ? row.bodyOffset : 0);
            oldBodyHeight = row.bodyHeight;
            oldRowHeight = row.height;
            const double footerTop = rowTop + row.footerOffset;
            if (row.footerHeight > 0 && oldScroll >= footerTop &&
                oldScroll < footerTop + row.footerHeight)
                footerAnchor = (oldScroll - footerTop) / row.footerHeight;
        }
        scroll->setContentScale(themeScale());
        const float bodyWidth = std::max(1.f, width - scroll->scrollbarGutter());
        const auto g =
            geometry(renderer, presentationBuffer(*buffer), model, bodyWidth, height, width);
        const bool reflow = c.width != bodyWidth || c.geometry.key != g.key;
        rebuild(*buffer, g, bodyWidth);
        if (selectedText) {
            selectedText->anchor.hint =
                identityIndex(selectedText->anchor.identity, selectedText->anchor.hint);
            selectedText->focus.hint =
                identityIndex(selectedText->focus.identity, selectedText->focus.hint);
            if (!orderedTextRange())
                clearTextSelection();
        }
        if (selectedIdentity &&
            !readable(*buffer, identityIndex(selectedIdentity, selectedIndexHint))) {
            selectedIdentity = navigationRevealIdentity = sourceJumpIdentity = 0;
            selectedIndexHint = absent;
        }
        c.policy.clear();
        if (const auto network = model.networks.find(buffer->server);
            network != model.networks.end()) {
            c.policy = network->second.nick + "|" + network->second.clientTagDeny + "|" +
                       network->second.caseMapping + "|" + network->second.state;
            for (const auto &cap : network->second.caps)
                c.policy += "|" + cap;
        }
        if (popupOwned && popupPolicy != privacyPolicy(*buffer))
            closePopup();
        const float gapExtent = std::max(32 * g.scale, g.header + 8 * g.scale);
        const float olderExtent = history->visible() ? gapExtent : 0;
        c.header = olderExtent;
        for (const auto &gap : c.gaps)
            if (gap.row == absent)
                c.header += gapExtent;
        setMessageButtonFont(*history, g.controlFont);
        history->setControlHeight(gapExtent);
        history->setPosition(0, 0);
        history->setSize(bodyWidth, olderExtent);
        empty->setFontSize(g.controlFont);
        setTextFont(*empty, themeMessageFont());
        empty->setPosition(12 * g.scale, c.header + 12 * g.scale);
        empty->setMaxWidth(std::max(1.f, bodyWidth - 24 * g.scale));
        double desired = oldScroll;
        const bool userNavigation = navigationRevealIdentity || !jumpTarget.empty() ||
                                    (focusRevealTarget && focusScrollActivity);
        size_t anchor = absent;
        if (navigationRevealIdentity) {
            const size_t target = identityIndex(navigationRevealIdentity, selectedIndexHint);
            navigationRevealIdentity = 0;
            if (target < c.rows.size()) {
                anchor = target;
                measure(renderer, *buffer, target);
                const auto &row = c.rows[target];
                const double start = c.header + c.heights.prefix(target) + (row.day ? g.day : 0) +
                                     (row.unread ? g.unread : 0);
                const double end = c.header + c.heights.prefix(target) + row.height;
                if (start < desired) {
                    desired = start;
                    pane.following = false;
                } else if (end > desired + height - occlusion)
                    desired = std::min(start, end - (height - occlusion));
                anchorKey.clear();
            }
        }
        bool sourceJump = false;
        if (!jumpTarget.empty()) {
            const auto target = c.ids.find(jumpTarget);
            if (target != c.ids.end() && target->second < c.rows.size() &&
                readable(*buffer, target->second)) {
                anchor = target->second;
                measure(renderer, *buffer, anchor);
                desired = c.header + c.heights.prefix(anchor) + c.rows[anchor].gapHeight +
                          c.rows[anchor].bodyOffset;
                selectedIdentity = c.rows[anchor].focusIdentity;
                sourceJumpIdentity = selectedIdentity;
                selectedIndexHint = anchor;
                sourceJump = true;
            }
            jumpTarget.clear();
        }
        if (!anchorKey.empty()) {
            const auto found = c.keys.find(anchorKey);
            if (found != c.keys.end()) {
                anchor = found->second;
                if (c.rows[anchor].hiddenActivity) {
                    const auto &hidden = c.rows[anchor];
                    if (hidden.activityBegin < anchor && c.rows[hidden.activityBegin].foolFold &&
                        !c.rows[hidden.activityBegin].activityExpanded)
                        anchor = hidden.activityBegin;
                    else {
                        const auto next = c.heights.at(c.heights.prefix(anchor));
                        anchor = next < c.rows.size() ? next : hidden.previousVisible;
                    }
                    anchorMeasured = false;
                    footerAnchor.reset();
                }
            }
            if (anchor < c.rows.size()) {
                measure(renderer, *buffer, anchor);
                const auto &row = c.rows[anchor];
                const double rowTop = c.header + c.heights.prefix(anchor) + row.gapHeight;
                if (footerAnchor) {
                    desired = rowTop + (row.footerHeight > 0
                                            ? row.footerOffset + *footerAnchor * row.footerHeight
                                            : row.contentEnd);
                } else
                    desired = ui_logic::anchoredBodyScroll(
                        oldScroll, oldBodyTop, rowTop + (anchorMeasured ? row.bodyOffset : 0),
                        oldBodyHeight, row.bodyHeight, reflow && anchorMeasured);
                const double rowEnd = rowTop + (row.height - row.gapHeight);
                if ((reflow || row.height != oldRowHeight) && desired >= rowEnd)
                    desired = std::nextafter(static_cast<float>(rowEnd),
                                             -std::numeric_limits<float>::infinity());
            }
        }
        if (anchor != absent) {
            // Resolve the actual destination viewport BEFORE committing a native
            // deferred jump, preserving the original body through prepend/reflow.
            for (size_t i = c.rows[anchor].previousVisible; i != absent;
                 i = c.rows[i].previousVisible) {
                if (c.header + c.heights.prefix(i + 1) < desired - 100 * g.scale)
                    break;
                desired += measure(renderer, *buffer, i);
            }
            for (size_t i = anchor + 1; i < c.rows.size() && c.header + c.heights.prefix(i) <
                                                                 desired + height + 150 * g.scale;
                 ++i) {
                if (c.rows[i].hiddenActivity) {
                    if (c.rows[i].activityEnd > i && c.rows[i].activityEnd != absent)
                        i = c.rows[i].activityEnd - 1;
                    continue;
                }
                measure(renderer, *buffer, i);
            }
        }
        const float typingHeight = footerHeight * typingExpansion;
        // A jump whose body cannot reach the top displays the last viewport, not
        // just the rows around that body. Resolve it before binding slots, without
        // resuming follow. The forward pass above has measured through the tail.
        const bool jumpAtTail =
            sourceJump &&
            desired + height > c.header + c.heights.prefix(c.rows.size()) + typingHeight;
        if ((pane.following && !revealingFocus) || jumpAtTail) {
            // Measure backwards from the tail, not an estimated index near the old
            // extent. Tall newest rows cannot push the bottom viewport into estimates.
            double covered = 0;
            size_t last = c.rows.empty() ? absent : c.rows.size() - 1;
            if (last != absent && c.rows[last].hiddenActivity)
                last = c.rows[last].previousVisible;
            for (size_t i = last; i != absent && covered < height + 150 * g.scale;
                 i = c.rows[i].previousVisible) {
                measure(renderer, *buffer, i);
                covered += c.rows[i].height;
            }
            desired =
                std::max(0., c.header + c.heights.prefix(c.rows.size()) + typingHeight - height);
        }
        desired = std::max(0., desired);
        std::vector<size_t> visible;
        size_t first = c.heights.at(std::max(0., desired - c.header - 100 * g.scale));
        for (size_t i = first;
             i < c.rows.size() && c.header + c.heights.prefix(i) < desired + height + 150 * g.scale;
             ++i) {
            if (c.rows[i].hiddenActivity) {
                if (c.rows[i].activityEnd > i && c.rows[i].activityEnd != absent)
                    i = c.rows[i].activityEnd - 1;
                continue;
            }
            const double delta = measure(renderer, *buffer, i);
            if (!pane.following && anchor != absent && i < anchor)
                desired += delta;
            visible.push_back(i);
            if (c.rows[i].activitySummary && !c.rows[i].activityExpanded)
                i = c.rows[i].activityEnd - 1;
        }
        c.prepared.insert(c.prepared.end(), c.materialized.begin(), c.materialized.end());
        for (const auto old : c.prepared)
            if (old < c.rows.size() && !std::binary_search(visible.begin(), visible.end(), old)) {
                if (textDrag.armed && c.rows[old].focusIdentity == textDrag.owner)
                    continue;
                c.rows[old].fragments.clear();
                c.rows[old].lines.clear();
                c.rows[old].fragmentsReady = false;
                c.rows[old].reactions.clear();
                c.rows[old].selectionText.reset();
                c.rows[old].selectionGeometryReady = false;
            }
        c.materialized = visible;
        // A hidden native-focused slot keeps its message until focus is pruned.
        // There is only one native focus, so pinning needs at most one extra slot.
        const bool pinnedFocus = std::any_of(slots.begin(), slots.end(), [&](const Slot &slot) {
            return nativeFocus(*slot.area, true) &&
                   (slot.buffer != active ||
                    std::none_of(visible.begin(), visible.end(),
                                 [&](size_t index) { return c.rows[index].key == slot.key; }));
        });
        const bool pinnedDrag =
            textDrag.armed && std::any_of(slots.begin(), slots.end(), [&](const Slot &slot) {
                return slot.buffer == active && slot.focusIdentity == textDrag.owner &&
                       std::none_of(visible.begin(), visible.end(), [&](size_t index) {
                           return c.rows[index].focusIdentity == textDrag.owner;
                       });
            });
        const bool dragOwnsFocus =
            pinnedDrag && std::any_of(slots.begin(), slots.end(), [&](const Slot &slot) {
                return slot.focusIdentity == textDrag.owner && nativeFocus(*slot.area, true);
            });
        while (slots.size() <
               visible.size() + size_t(pinnedFocus) + size_t(pinnedDrag && !dragOwnsFocus)) {
            auto area = std::make_unique<InputArea>();
            auto *observer = area.get();
            area->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT, BTN_RIGHT}));
            area->setPassiveTouchPress(true);
            area->setFocusOnPointerPress(false);
            area->setFocusable(true);
            area->setTabStop(true);
            area->setTooltip(
                "Tap message background or timestamp for actions. "
                "Right-click or Menu / Shift+F10 also works; dragging does not open actions.");
            std::weak_ptr<int> guard = alive;
            area->setOnFocusGain([this, guard] {
                if (!guard.expired())
                    visuals();
            });
            area->setOnFocusLoss([this, guard] {
                if (!guard.expired())
                    visuals();
            });
            const size_t slotIndex = slots.size();
            area->setOnPress([this, slotIndex](const auto &pointer) {
                auto &slot = slots[slotIndex];
                if (pointer.pressed) {
                    cancelFocusReveal();
                    const auto *surface = slot.material;
                    float surfaceX = 0, surfaceY = 0;
                    if (surface)
                        Node::mapFromScene(surface, pointer.sceneX, pointer.sceneY, surfaceX,
                                           surfaceY);
                    slot.clickArmed =
                        cache && (cache->geometry.dense() ||
                                  (surface && surfaceX >= 0 && surfaceX < surface->width() &&
                                   surfaceY >= 0 && surfaceY < surface->height()));
                    slot.pressX = pointer.localX;
                    slot.pressY = pointer.localY;
                    textDrag.suppressedClick = 0;
                    if (pointer.button == BTN_LEFT) {
                        if (beginTextSelection(slot, pointer, *slot.area)) {
                            if (!current() ||
                                (current()->kind != "mentions" && current()->kind != "search"))
                                slot.clickArmed = false;
                        } else
                            clearTextSelection();
                    }
                } else {
                    finishTextSelection(slot.focusIdentity);
                    if (std::max(std::abs(pointer.localX - slot.pressX),
                                 std::abs(pointer.localY - slot.pressY)) > 4 * themeScale())
                        slot.clickArmed = false;
                }
            });
            area->setOnMotion([this, slotIndex](const auto &pointer) {
                auto &slot = slots[slotIndex];
                if (slot.clickArmed &&
                    std::max(std::abs(pointer.localX - slot.pressX),
                             std::abs(pointer.localY - slot.pressY)) > 4 * themeScale())
                    slot.clickArmed = false;
                if (textDrag.armed && textDrag.owner == slot.focusIdentity)
                    moveTextSelection(*slot.area, pointer);
            });
            area->setOnCancel([this, guard, slotIndex] {
                if (!guard.expired()) {
                    slots[slotIndex].clickArmed = false;
                    cancelTextDrag(slots[slotIndex].focusIdentity);
                }
            });
            area->setOnClick([this, slotIndex](const auto &pointer) {
                auto &slot = slots[slotIndex];
                const bool armed = std::exchange(slot.clickArmed, false);
                if (!armed || !slot.area->visible() || slot.buffer != active ||
                    slot.area->excludeSubtreeFromTabOrder())
                    return;
                if (consumeSelectionClick(slot.focusIdentity))
                    return;
                if (pointer.button == BTN_LEFT && cache && slot.index < cache->rows.size() &&
                    cache->rows[slot.index].activitySummary &&
                    (!cache->rows[slot.index].foolFold ||
                     !cache->rows[slot.index].activityExpanded)) {
                    toggleActivity(slot.focusIdentity);
                    return;
                }
                const auto *buffer = current();
                if (pointer.button == BTN_LEFT && buffer && revealPolicyCurrent(*buffer) &&
                    cache->messagesRevision == buffer->messagesRevision &&
                    slot.index < cache->rows.size() &&
                    cache->rows[slot.index].focusIdentity == slot.focusIdentity &&
                    concealedFool(*buffer, slot.index)) {
                    cache->rows[slot.index].foolOpen = true;
                    cache->projectionFrom = std::min(cache->projectionFrom, slot.index);
                    view.markLayoutDirty();
                    return;
                }
                if (pointer.button == BTN_LEFT && current() &&
                    (current()->kind == "mentions" || current()->kind == "search")) {
                    clearTextSelection();
                    openOriginal(active, slot.key);
                    return;
                }
                if (pointer.button == BTN_LEFT || pointer.button == BTN_RIGHT)
                    menu(*slot.area, active, slot.key, pointer);
            });
            area->setOnKeyDown([this, slotIndex](const auto &key) {
                const auto &slot = slots[slotIndex];
                if (key.pressed && !key.preedit && !key.modifiers && slot.buffer == active &&
                    !slot.area->excludeSubtreeFromTabOrder() && cache &&
                    slot.index < cache->rows.size() && cache->rows[slot.index].activitySummary &&
                    (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_KP_Enter ||
                     key.sym == XKB_KEY_space)) {
                    toggleActivity(slot.focusIdentity);
                    return;
                }
                if (key.pressed && !key.preedit && !key.modifiers && key.sym == XKB_KEY_Return &&
                    !slot.area->excludeSubtreeFromTabOrder())
                    if (const auto *buffer = current();
                        buffer && (buffer->kind == "search" || sourceCaptionVisible(*buffer))) {
                        openOriginal(slot.buffer, slot.key);
                        return;
                    }
                if (contextKey(key) && !slots[slotIndex].area->excludeSubtreeFromTabOrder())
                    menu(*slots[slotIndex].area, active, slots[slotIndex].key);
            });
            auto ring = std::make_unique<RectNode>();
            auto *focusRing = ring.get();
            ring->setHitTestVisible(false);
            ring->setVisible(false);
            ring->setZIndex(10);
            area->addChild(std::move(ring));
            canvas->addChild(std::move(area));
            Slot slot{};
            slot.area = observer;
            slot.focusRing = focusRing;
            slots.push_back(std::move(slot));
        }
        // Keep native child identity/focus for rows that remain in the viewport.
        // Only entering rows consume an unused slot; appending one message does
        // not recreate every already-visible control.
        std::vector<bool> used(slots.size(), false);
        for (const auto index : visible) {
            auto slot = std::find_if(slots.begin(), slots.end(), [&](const Slot &candidate) {
                return candidate.buffer == active && candidate.key == c.rows[index].key;
            });
            if (slot == slots.end())
                slot = std::find_if(slots.begin(), slots.end(), [&](const Slot &candidate) {
                    const auto position = size_t(&candidate - slots.data());
                    if (used[position] || nativeFocus(*candidate.area, true) ||
                        (textDrag.armed && candidate.focusIdentity == textDrag.owner))
                        return false;
                    return candidate.buffer != active ||
                           std::none_of(visible.begin(), visible.end(), [&](size_t row) {
                               return c.rows[row].key == candidate.key;
                           });
                });
            if (slot != slots.end()) {
                used[size_t(slot - slots.begin())] = true;
                bind(renderer, *slot, *buffer, index);
            }
        }
        if (textDrag.armed) {
            const auto captured = std::find_if(slots.begin(), slots.end(), [&](const Slot &slot) {
                return slot.buffer == active && slot.focusIdentity == textDrag.owner;
            });
            const size_t index = identityIndex(textDrag.owner);
            if (captured != slots.end() && index < c.rows.size()) {
                used[size_t(captured - slots.begin())] = true;
                captured->index = index;
                captured->area->setPosition(
                    0, float(c.header + c.heights.prefix(index) + c.rows[index].gapHeight));
                captured->area->setSize(
                    c.width, float(c.rows[index].height - c.rows[index].gapHeight) -
                                 std::max(0.f, g.spacing(buffer->messages[index].presence)));
            }
        }
        for (size_t i = 0; i < slots.size(); ++i)
            if (!used[i]) {
                cancelEntrance(slots[i]);
                rememberActionFocus(slots[i], *slots[i].area);
                if (slots[i].area->visible() || slots[i].area->pressed() || slots[i].clickArmed)
                    cancelMessagePresses(*slots[i].area);
                slots[i].area->setVisible(false);
            }
        bool visibleGap = false;
        bool historyPending = this->historyPending(*buffer);
        const bool gapReady = effectivelyVisible() && historyReady(model, *buffer);
        float edgeOffset = olderExtent;
        // The newest visible event is stable across inserts and body remeasurement.
        size_t approachRow =
            c.rows.empty() ? absent
                           : std::min(c.rows.size() - 1,
                                      c.heights.at(std::max(0., desired + height - c.header)));
        // A gap/header-only edge has no nameable event; do not invent one.
        while (approachRow != absent &&
               (c.rows[approachRow].hiddenActivity ||
                c.header + c.heights.prefix(approachRow) + c.rows[approachRow].gapHeight >=
                    desired + height))
            approachRow = c.rows[approachRow].previousVisible;
        if (approachRow != absent && c.header + c.heights.prefix(approachRow + 1) <= desired)
            approachRow = absent;
        const uint64_t approachIdentity =
            approachRow < c.rows.size() ? c.rows[approachRow].focusIdentity : 0;
        for (size_t i = 0; i < c.gaps.size(); ++i) {
            if (i == gapButtons.size()) {
                auto button = std::make_unique<Button>();
                button->setVariant(ButtonVariant::Ghost);
                gapButtons.push_back({button.get(), {}});
                canvas->addChild(std::move(button));
            }
            auto &control = gapButtons[i];
            auto *button = control.button;
            const auto &gap = c.gaps[i];
            button->setVisible(true);
            button->setEnabled(false);
            button->setText(gap.unavailable ? "Missing messages unavailable" : "Missing messages");
            button->setTooltip(gap.unavailable
                                   ? "The server could not supply this missing history"
                                   : "Missing history loads when this interval is visible");
            setMessageButtonFont(*button, g.controlFont);
            button->setControlHeight(gapExtent);
            if (control.source != buffer->id || control.id != gap.id) {
                control.source = buffer->id;
                control.id = gap.id;
                button->inputArea()->setTabFocusKey("transcript:" + std::to_string(pane.id) +
                                                    ":history-gap:" + std::to_string(gap.id));
                const auto source = buffer->id;
                const auto id = gap.id;
                button->setOnClick([this, source, id] {
                    auto *buffer = current();
                    if (!buffer || buffer->id != source || buffer->loading ||
                        !effectivelyVisible() || !historyReady(model, *buffer))
                        return;
                    const auto metadata = std::find_if(
                        buffer->historyState.gaps.begin(), buffer->historyState.gaps.end(),
                        [id](const auto &gap) { return gap.id == id; });
                    if (metadata == buffer->historyState.gaps.end() || metadata->unavailable ||
                        std::any_of(model.actions.begin(), model.actions.end(), [&](const auto &a) {
                            return a.buffer == source &&
                                   (a.type == "history" || a.type == "history-gap");
                        }))
                        return;
                    focus(pane.id);
                    model.actions.push_back({"history-gap", source, std::to_string(id), {}});
                });
            }
            double top = edgeOffset;
            if (gap.row < c.rows.size())
                top = c.header + c.heights.prefix(gap.row) + gap.offset;
            else
                edgeOffset += gapExtent;
            button->setPosition(0, float(top));
            button->setSize(bodyWidth, gapExtent);
            if (!gap.unavailable && top + gapExtent > desired && top < desired + height) {
                visibleGap = true;
                const auto attempted = c.gapDemandAnchors.find(gap.id);
                const size_t previousRow = attempted == c.gapDemandAnchors.end()
                                               ? absent
                                               : identityIndex(attempted->second.identity);
                // Moving/reflowing the seam is not navigation. Require an actual
                // viewport move AND a strictly older canonical event (including ties).
                const bool deeper = previousRow != absent && approachRow < previousRow &&
                                    attempted->second.navigation != c.gapNavigation;
                if (attempted != c.gapDemandAnchors.end() && gapReady && !historyPending)
                    attempted->second.navigation = c.gapNavigation;
                if (gapReady && !historyPending &&
                    (attempted == c.gapDemandAnchors.end() || deeper)) {
                    c.gapDemandAnchors[gap.id] = {approachIdentity, c.gapNavigation};
                    model.actions.push_back(
                        {"history-gap", buffer->id, std::to_string(gap.id), {}});
                    historyPending = true;
                }
            }
            if (!gap.unavailable && historyPending)
                button->setText("Loading missing messages…");
            else if (!gap.unavailable && gapReady && c.gapDemandAnchors.contains(gap.id)) {
                button->setEnabled(true);
                button->setText("Retry missing messages");
            }
        }
        for (size_t i = c.gaps.size(); i < gapButtons.size(); ++i)
            gapButtons[i].button->setVisible(false);
        const bool olderAvailable =
            !buffer->server.empty() && (buffer->kind == "channel" || buffer->kind == "query");
        if (c.historyDemandActive && !historyPending && !visibleGap && history->visible() &&
            olderAvailable && desired <= gapExtent) {
            const auto *oldestMessage = oldestHistoryMessage(*buffer);
            const auto oldest = oldestMessage ? oldestMessage->id : std::string{};
            const auto key = "older:" + oldest;
            if (c.historyDemandKeys.insert(key).second) {
                model.actions.push_back({"history", buffer->id, {}, oldest});
            }
        }
        const double rowsEnd = c.header + c.heights.prefix(c.rows.size());
        if (mentionHost && !(game && game->playing())) {
            const auto mentions = retainedMentions(*buffer);
            const auto position = mentionPosition(*buffer, mentions);
            mentionHost->setMentions(
                {mentions.size(), position > 0, position + 1 < mentions.size()});
        }
        const float controlHeight =
            std::max(28 * g.scale,
                     renderer.fontRowExtent(g.controlFont, themeMessageFont()) + 4 * g.scale);
        const float jumpExtent = 36 * g.scale;
        const float jumpTop = std::max(0.f, height - occlusion - jumpExtent - 8 * g.scale);
        const float typingTop =
            float(rowsEnd) + (buffer->messages.empty() ? g.header + 24 * g.scale : 0);
        typing->setPosition(8 * g.scale, typingTop);
        typing->setSize(0, 0);
        typing->setVisible(typingHeight > 0 && !typingParticipants.empty());
        const float trayWidth = std::max(1.f, bodyWidth - 16 * g.scale);
        typingPaint->setClipChildren(true);
        typingPaint->setSize(trayWidth, footerHeight);
        typingReveal->setSize(trayWidth, typingHeight);
        typingReveal->setClipChildren(true);
        typingReveal->setPixelPartitionClip(0, 0, trayWidth, typingHeight);
        setTypingOverflowInteractive(typingActive && typingHeight >= footerHeight - .01f &&
                                     typingTop >= desired - .01 &&
                                     typingTop + footerHeight <= desired + height + .01);
        typingPhrase->setText(typingParticipants.size() == 1 ? "is typing" : "are typing");
        setTextFont(*typingPhrase, themeMessageFont());
        const float typingFont = g.metadataFont;
        const float dotScale = typingFont / 14.f;
        const float textGap = 5 * dotScale;
        const float overflowPadding = 2 * g.scale;
        float overflowWidth = 40 * g.scale;
        for (size_t shown = 0; shown <= typingNicks.size() && shown < typingParticipants.size();
             ++shown) {
            const auto metrics =
                renderer.measureText("+" + std::to_string(typingParticipants.size() - shown),
                                     typingFont, themeMessageFont());
            overflowWidth = std::max(overflowWidth,
                                     std::ceil(std::max(metrics.width, metrics.inkRight)) +
                                         2 * overflowPadding);
        }
        typingPhrase->setFontSize(typingFont);
        typingPhrase->setColor(themePairedForeground(themeConversationBackdrop(),
                                                     themeForegroundColor("on_surface_variant")));
        const float dotsWidth = std::min(22 * dotScale, trayWidth);
        bool reserveOverflow = typingParticipants.size() > typingNicks.size();
        const auto phraseMetrics =
            renderer.measureText(typingPhrase->text(), typingFont, themeMessageFont());
        const float fullPhraseWidth =
            std::ceil(std::max(phraseMetrics.width, phraseMetrics.inkRight));
        float phraseWidth = std::floor(std::min(
            std::max(0.f, trayWidth - dotsWidth - (reserveOverflow ? overflowWidth + textGap : 0)),
            fullPhraseWidth));
        float phraseReserve = phraseWidth + dotsWidth;
        const float avatarSize = g.bubbles ? g.metrics.avatarSize * g.scale
                                           : std::min(20 * g.scale, g.compactAvatarSize());
        const float avatarStep = avatarSize * .5625f;
        const float avatarGap = 8 * g.scale;
        size_t avatarCount = g.avatars ? std::min(typingParticipants.size(), size_t(3)) : 0;
        while (avatarCount && 4 * g.scale + avatarSize + avatarStep * (avatarCount - 1) +
                                      avatarGap + 60 * g.scale + phraseReserve >
                                  trayWidth)
            --avatarCount;
        const auto typingNetwork = model.networks.find(buffer->server);
        const std::string_view typingMapping =
            typingNetwork == model.networks.end()
                ? std::string_view("rfc1459")
                : std::string_view(typingNetwork->second.caseMapping);
        for (size_t i = 0; i < typingAvatars.size(); ++i) {
            auto &avatar = typingAvatars[i];
            const bool visible = i < avatarCount;
            avatar.background->setVisible(visible);
            avatar.initial->setVisible(false);
            avatar.image->setVisible(false);
            if (!visible)
                continue;
            const auto &nick = typingParticipants[i];
            const auto color = nickColor(model, nick, buffer->server);
            const bool changed = avatar.nick != nick || avatar.mapping != typingMapping ||
                                 avatar.style != model.settings.avatarStyle ||
                                 avatar.color != color;
            if (changed) {
                avatar.nick = nick;
                avatar.mapping = typingMapping;
                avatar.style = model.settings.avatarStyle;
                avatar.color = color;
                avatar.initial->setText(nativeAvatarInitials(nick));
                if (avatar.style == "sprite") {
                    avatar.image->clear(renderer);
                    setFoundryAvatar(*avatar.image, renderer, nick, color, typingMapping);
                }
            }
            const bool sprite = avatar.style == "sprite" && avatar.image->hasImage();
            auto style = avatar.background->style();
            style.fill = sprite ? themeSurfaceColor("surface_container_high")
                                : themeSurfaceFill(brighten(color, .18f));
            style.radius = nativeAvatarRadius(avatarSize);
            avatar.background->setStyle(style);
            const float x = 4 * g.scale + avatarStep * i;
            const float y = std::max(0.f, (footerHeight - avatarSize) / 2);
            avatar.background->setPosition(x, y);
            avatar.background->setSize(avatarSize, avatarSize);
            avatar.image->setVisible(sprite);
            avatar.initial->setVisible(!sprite);
            if (sprite) {
                avatar.image->setPosition(x, y);
                avatar.image->setSize(avatarSize, avatarSize);
                avatar.image->setRadius(style.radius.tl);
            } else {
                avatar.initial->setColor(color);
                setTextFont(*avatar.initial, themeMessageFont());
                avatar.initial->setFontSize(avatarSize * .55f);
                avatar.placement.place(*avatar.initial, renderer, x, y, avatarSize, avatarSize);
            }
        }
        const float avatarTextStart =
            avatarCount ? 4 * g.scale + avatarSize + avatarStep * (avatarCount - 1) + avatarGap
                        : 10 * g.scale;
        float typingX = 0, textStart = 0;
        const float nameHeight = renderer.fontRowExtent(typingFont, themeMessageFont());
        const float textY = std::max(0.f, (footerHeight - nameHeight) / 2);
        size_t shown = 0;
        if (typingColorKey != g.key) {
            typingColorKey = g.key;
            for (size_t i = 0; i < typingNicks.size() && i < typingParticipants.size(); ++i)
                typingNickColors[i] = nickTextColor(model, typingParticipants[i], buffer->server,
                                                    themeSurfaceColor("surface_container_low"));
        }
        for (;;) {
            typingX =
                std::min(avatarTextStart, std::max(0.f, trayWidth - phraseReserve -
                                                            (reserveOverflow ? overflowWidth : 0)));
            textStart = typingX;
            shown = 0;
            for (size_t i = 0; i < typingNicks.size(); ++i) {
                auto *name = typingNicks[i];
                const bool exists = i < typingParticipants.size();
                const bool needsOverflow = typingParticipants.size() > i + 1;
                const float available =
                    std::floor(std::max(0.f, trayWidth - typingX - phraseReserve - textGap -
                                                 (needsOverflow ? overflowWidth + textGap : 0)));
                const bool visible = exists && shown == i && available >= 12 * g.scale;
                name->setVisible(visible);
                if (!visible)
                    continue;
                setTextFont(*name, themeMessageFont());
                name->setFontSize(typingFont);
                name->setColor(typingNickColors[i]);
                name->setMaxWidth(available);
                const auto nameMetrics = renderer.measureText(name->text(), typingFont,
                                                              themeMessageFont(), available, 1);
                name->setMinWidth(std::min(
                    available, std::ceil(std::max(nameMetrics.width, nameMetrics.inkRight))));
                name->measure(renderer);
                const float w = name->width();
                name->setPosition(typingX, textY);
                typingX += w + textGap;
                ++shown;
            }
            if (shown < typingParticipants.size() && !reserveOverflow) {
                reserveOverflow = true;
                phraseWidth = std::floor(
                    std::min(std::max(0.f, trayWidth - dotsWidth - overflowWidth - textGap),
                             fullPhraseWidth));
                phraseReserve = phraseWidth + dotsWidth;
                continue;
            }
            if (typingShown != shown) {
                const bool addedSeparator = shown > 1 && typingShown <= 1;
                typingShown = shown;
                for (size_t i = 0; i < typingNicks.size(); ++i)
                    typingNicks[i]->setText(i < typingParticipants.size()
                                                ? typingParticipants[i] +
                                                      (i == 0 && shown > 1 ? "," : "")
                                                : "");
                if (addedSeparator)
                    continue;
            }
            break;
        }
        const size_t remaining = typingParticipants.size() - shown;
        if (typingRemaining != remaining) {
            typingRemaining = remaining;
            typingOverflow->setText(remaining ? "+" + std::to_string(remaining) : "");
        }
        typingOverflow->setVisible(remaining > 0);
        typingOverflow->setExcludeSubtreeFromTabOrder(remaining == 0 || !typingOverflowInteractive);
        setMessageButtonFont(*typingOverflow, typingFont);
        typingOverflow->setPadding(0, overflowPadding);
        typingOverflow->setPosition(typingX, textY);
        const float overflowExtent =
            std::min(overflowWidth, std::max(0.f, trayWidth - typingX - phraseReserve - textGap));
        typingOverflow->setSize(overflowExtent, nameHeight);
        typingOverflow->setControlHeight(nameHeight);
        typingOverflow->setRadius(
            std::min({g.cornerRadius, overflowExtent * .5f, nameHeight * .5f}));
        if (remaining)
            typingX += overflowExtent + textGap;
        else
            closeTypingList();
        typingX = std::min(typingX, std::max(0.f, trayWidth - phraseReserve));
        typingPhrase->setMaxWidth(std::max(1.f, phraseWidth));
        typingPhrase->setMinWidth(phraseWidth);
        typingPhrase->setVisible(phraseWidth > 0);
        typingPhrase->measure(renderer);
        typingPhrase->setPosition(typingX, textY);
        const auto paintedPhrase =
            renderer.measureText(typingPhrase->text(), typingFont, themeMessageFont(),
                                 typingPhrase->textWrapWidth(), 1);
        typingX += std::max(phraseWidth, paintedPhrase.inkRight - 5 * dotScale);
        for (size_t i = 0; i < typingDots.size(); ++i) {
            typingDots[i]->setPosition(typingX + (5 + i * 7) * dotScale, textY + nameHeight * .65f);
            typingDots[i]->setSize(std::min(3 * dotScale, trayWidth), 3 * dotScale);
            typingDots[i]->setVisible(typingX + (8 + i * 7) * dotScale <= trayWidth);
        }
        typing->layout(renderer);
        if (typingListOpen) {
            typingList->setSize(width, height);
            typingDismiss->setSize(width, height);
            const float listWidth = std::max(0.f, std::min(280 * g.scale, width - 16 * g.scale));
            const float listHeader = std::max(32 * g.scale, controlHeight + 4 * g.scale);
            const float listHeight =
                std::min(listHeader + typingParticipants.size() * controlHeight + 8 * g.scale,
                         std::max(0.f, typingTop - float(desired) - 8 * g.scale));
            const float listX =
                std::clamp(typing->x() + textStart, 0.f, std::max(0.f, width - listWidth));
            const float listY =
                std::max(0.f, typingTop - float(desired) - listHeight - 4 * g.scale);
            typingListSurface->setPosition(listX, listY);
            typingListSurface->setSize(listWidth, listHeight);
            auto listStyle = typingListSurface->style();
            listStyle.fill = themeForegroundColor("surface_container_high");
            listStyle.radius = std::min({g.cornerRadius, listWidth * .5f, listHeight * .5f});
            typingListSurface->setStyle(listStyle);
            typingListTitle->setColor(
                themePairedForeground(listStyle.fill, themeForegroundColor("on_surface")));
            typingListTitle->setPosition(listX + 8 * g.scale, listY + 4 * g.scale);
            typingListTitle->setFontSize(g.controlFont);
            setTextFont(*typingListTitle, themeMessageFont());
            typingListTitle->setMaxWidth(std::max(1.f, listWidth - 16 * g.scale));
            typingListScroll->setPosition(listX, listY + listHeader);
            typingListScroll->setSize(listWidth, std::max(0.f, listHeight - listHeader));
            typingListScroll->setContentScale(g.scale);
            typingListScroll->content()->setGap(0);
            for (size_t i = 0; i < typingListScroll->content()->children().size(); ++i) {
                auto &row = *static_cast<Flex *>(typingListScroll->content()->children()[i].get());
                auto *name = static_cast<Label *>(row.children().front().get());
                name->setFontSize(g.controlFont);
                setTextFont(*name, themeMessageFont());
                name->setColor(
                    nickTextColor(model, typingParticipants[i], buffer->server, listStyle.fill));
                name->setMaxWidth(std::max(1.f, listWidth - 24 * g.scale));
                row.setMinHeight(controlHeight);
                row.setMaxHeight(controlHeight);
                row.setPadding(0, 8 * g.scale);
            }
            typingList->layout(renderer);
        }
        const float extent =
            std::max(height, float(rowsEnd) + typingHeight +
                                 (buffer->messages.empty() ? g.header + 24 * g.scale : 0));
        canvas->setSize(bodyWidth, extent);
        keys->setSize(bodyWidth, extent);
        keys->setZIndex(-1);
        if (pane.following && !revealingFocus)
            desired = std::max(0., double(extent - height));
        c.scroll = float(desired);
        // No-op restoration must not cancel native wheel motion between frame ticks.
        if (!revealingFocus && (switched || c.scroll != scroll->scrollOffset()))
            scroll->requestScrollToOffset(c.scroll);
        // Binding can remove the requested action. Reuse its computed anchor, but give the
        // normal measured tail/viewport path one pass before committing a native offset.
        if (revealingFocus && !validFocusReveal()) {
            layout(renderer, false);
            return;
        }
        scroll->layout(renderer);
        if (!scrollbarCanShow())
            resetScrollbar();
        c.scroll = scroll->scrollOffset();
        // Choose once after the final scroll and typing-footer adjustment. Further packets in
        // a burst refresh only the quiet-gap clock, never the active wave or a deferred queue.
        uint64_t newestBreach = 0;
        for (const auto index : c.arrivals)
            if (index < c.rows.size()) {
                auto &arrival = c.rows[index];
                const double top =
                    c.header + c.heights.prefix(index) + arrival.gapHeight + arrival.bodyOffset;
                if (arrival.hiddenActivity || top >= c.scroll + height ||
                    top + arrival.bodyHeight <= c.scroll) {
                    arrival.entranceStarted = -1;
                } else if (model.settings.incomingMotion == SendMotion::IonBreach &&
                           readEligible && pane.following && !switched && !revealingFocus &&
                           (buffer->kind == "channel" || buffer->kind == "query")) {
                    const auto &entry = buffer->messages[index];
                    if (entry.liveChat && !entry.own && !entry.pending && !entry.deleted &&
                        entry.arrival > breachAfter && !arrival.lines.empty() &&
                        arrival.bodyHeight > 0) {
                        const auto &line = arrival.lines.front();
                        const double source = top + line.top + line.height * .5f;
                        if (source >= c.scroll && source < c.scroll + height)
                            newestBreach = arrival.focusIdentity;
                    }
                }
            }
        if (newestBreach) {
            if (!breachRow && model.now - lastBreachArrival >= .12)
                breachRow = newestBreach;
            lastBreachArrival = model.now;
        }
        c.arrivals.clear();
        bool settledReveal = revealingFocus;
        unseen->setPadding(0);
        unseen->setGlyphSize(20 * g.scale);
        unseen->setRadius(jumpExtent * .5f);
        unseen->setControlHeight(jumpExtent);
        unseen->setSize(jumpExtent, jumpExtent);
        unseen->setPosition(std::max(0.f, bodyWidth - jumpExtent - 12 * g.scale), jumpTop);
        arranging = false;
        switched = false;
        if (userNavigation && scroll->scrollOffset() != oldScroll)
            revealScrollbar();
        focusScrollActivity = false;
        syncScrollbar();
        visuals();
        if (restoreActionFocus()) {
            const float beforeReveal = scroll->scrollOffset();
            // Consume focus-callback reveals now, without treating them as user scrolling.
            if (focusRevealTarget && !focusScrollActivity && !userNavigation)
                cancelFocusReveal();
            const bool queuedReveal = validFocusReveal();
            arranging = true;
            scroll->layout(renderer);
            arranging = false;
            c.scroll = scroll->scrollOffset();
            settledReveal = settledReveal || queuedReveal || c.scroll != beforeReveal;
        }
        if (settledReveal && validFocusReveal()) {
            float left, top, right, bottom, viewLeft, viewTop, viewRight, viewBottom;
            Node::transformedBounds(dispatcher->focusedArea(), left, top, right, bottom);
            Node::transformedBounds(scroll, viewLeft, viewTop, viewRight, viewBottom);
            const float delta =
                std::max(0.f, std::min(top - viewTop, bottom - (viewBottom - occlusion)));
            if (delta > 0) {
                arranging = true;
                scroll->setScrollOffset(scroll->scrollOffset() + delta);
                scroll->layout(renderer);
                arranging = false;
                c.scroll = scroll->scrollOffset();
                // Bind rows entering the corrected viewport before painting this frame.
                settleFocusReveal(true, userNavigation);
                layout(renderer, false);
                return;
            }
        }
        if (settledReveal || c.pendingArrivals > 0)
            settleFocusReveal(settledReveal, userNavigation);
        c.following = pane.following;
        c.unseen = pane.unseen;
        showConversationAffordance(*unseen,
                                   !buffer->messages.empty() && scroll->maxScrollOffset() > 1 &&
                                       scroll->maxScrollOffset() - scroll->scrollOffset() > 1 &&
                                       bodyWidth >= jumpExtent + 24 * g.scale &&
                                       height >= occlusion + jumpExtent + 8 * g.scale,
                                   model.settings);
        unseen->setTooltip(pane.unseen > 0
                               ? "Jump to latest (" + std::to_string(pane.unseen) + " new messages)"
                               : "Jump to latest");
        unseen->layout(renderer);
        if (textDrag.armed && textDrag.active)
            moveTextSelection(textDrag.x, textDrag.y);
        visuals();
        updateGame(renderer, *buffer);
        markRead(*buffer);
        if (!visible.empty() && std::ranges::none_of(slots, [&](const Slot &slot) {
                return slot.area->visible() && (slot.preview || slot.mark.started >= 0 ||
                                                c.rows[slot.index].entranceStarted >= 0);
            })) {
            const double start = c.heights.prefix(visible.front());
            const double end = c.heights.prefix(visible.back() + 1);
            // Refill before reaching the edge of the materialized overscan.
            preparedScrollRange.emplace(start == 0 ? 0 : c.header + start + 50 * g.scale,
                                        end == c.heights.prefix(c.rows.size())
                                            ? scroll->maxScrollOffset()
                                            : c.header + end - height - 75 * g.scale);
        }
    }
};

TranscriptView::TranscriptView(Model &model, PaneState &pane, TextClipboard &clipboard,
                               UiCommand command, FocusPane focus)
    : impl(std::make_unique<Impl>(*this, model, pane, clipboard, std::move(command),
                                  std::move(focus))) {}
TranscriptView::~TranscriptView() = default;
void TranscriptView::sync() { impl->sync(); }
void TranscriptView::setMentionHost(BufferTitleLine &host) { impl->mentionHost = &host; }
void TranscriptView::activateMention(int direction) { impl->navigateMention(direction); }
FurnaceSurface *TranscriptView::gameSurface() const { return impl->game; }
void TranscriptView::setFurnaceHost(FurnaceSessions &bank, Node &hudHost,
                                    std::function<void(bool)> leave) {
    impl->gameBank = &bank;
    impl->gameHud = &hudHost;
    impl->gameLeave = std::move(leave);
}
bool TranscriptView::startGame(FurnaceGame mode) {
    auto &v = *impl;
    const auto *buffer = v.current();
    if (!buffer || buffer->kind != "channel" || buffer->archived || v.active != v.pane.buffer)
        return false;
    auto snapshot = v.gameSnapshot(*buffer, mode);
    if (!snapshot.playable())
        return false;
    if (!v.game)
        v.createGame();
    v.cancelAutoscroll();
    v.cancelFocusReveal();
    v.cancelFurnaceArrivals();
    v.closePopup();
    v.closeTypingList();
    v.game->setPosition(v.scroll->x(), v.scroll->y());
    v.game->setSize(v.scroll->width(), v.scroll->height());
    v.game->open(*v.gameBank, v.model, *buffer, mode, std::move(snapshot), v.gameHud,
                 v.selectionRenderer);
    v.gameHud->setVisible(mode != FurnaceGame::Aquarium);
    v.setGameTranscript(true);
    setReadEligible(false);
    return true;
}
void TranscriptView::setFurnaceContext(bool present, bool windowActive) {
    auto &v = *impl;
    const bool changed = v.gamePresent != present || v.gameWindowActive != windowActive;
    v.gamePresent = present;
    v.gameWindowActive = windowActive;
    if (v.game && changed) {
        if (!present) {
            if (v.game->actionGame())
                v.game->shelve();
            else
                v.game->pause();
        } else {
            v.game->setSuspended(!windowActive);
            markLayoutDirty();
        }
    }
}
void TranscriptView::setOnNickMenu(
    std::function<void(std::string, std::optional<InputArea::PointerData>)> callback) {
    impl->onNickMenu = std::move(callback);
}
void TranscriptView::setOnQuote(
    std::function<bool(std::string_view, std::string_view)> callback) {
    impl->onQuote = std::move(callback);
}
void TranscriptView::setInputDispatcher(InputDispatcher &dispatcher) {
    if (impl->dispatcher != &dispatcher) {
        impl->cancelFocusReveal();
        impl->actionFocus.reset();
        impl->dispatcher = &dispatcher;
    }
}
void TranscriptView::noteFocusReveal(bool userInitiated) {
    if (auto *focused = impl->dispatcher ? impl->dispatcher->focusedArea() : nullptr;
        focused && !focused->tabFocusKey().empty())
        for (Node *node = focused; node; node = node->parent())
            if (node == this) {
                impl->focusRevealTarget = focused->tabFocusKey();
                impl->focusScrollActivity =
                    userInitiated && !impl->arranging && !impl->restoringActionFocus;
                break;
            }
}
void TranscriptView::cancelFocusReveal() { impl->cancelFocusReveal(); }
bool TranscriptView::handleKey(const InputArea::KeyData &key) { return impl->handleKey(key); }
bool TranscriptView::handleTypingKey(const InputArea::KeyData &key) {
    return impl->handleTypingKey(key);
}
bool TranscriptView::navigateMessage(int delta) { return impl->navigateMessage(delta); }
bool TranscriptView::scrollHalfPage(int direction) { return impl->scrollHalfPage(direction); }
bool TranscriptView::scrollToBoundary(bool newest) { return impl->scrollToBoundary(newest); }
bool TranscriptView::beginAutoscroll(float x, float y) { return impl->beginAutoscroll(x, y); }
void TranscriptView::moveAutoscroll(float y) { impl->autoscrollPointer = y; }
bool TranscriptView::cancelAutoscroll() { return impl->cancelAutoscroll(); }
bool TranscriptView::jumpToSourceMessage(std::string_view id) {
    return impl->jumpToSourceMessage(id);
}
std::optional<TranscriptMessageTarget> TranscriptView::selectedMessage() const {
    return impl->selectedMessage();
}
std::optional<TranscriptMessageTarget>
TranscriptView::resolveMessage(const TranscriptMessageTarget &target) const {
    return impl->resolveMessage(target);
}
bool TranscriptView::replyToMessage(const TranscriptMessageTarget &target) {
    return impl->replyToMessage(target);
}
bool TranscriptView::quoteToDraft(const TranscriptMessageTarget &target) {
    return impl->quoteToDraft(target);
}
bool TranscriptView::reactToMessage(const TranscriptMessageTarget &target, std::string emoji) {
    return impl->reactToMessage(target, std::move(emoji));
}
bool TranscriptView::copySelection() { return impl->copySelection(); }
bool TranscriptView::copySelectedMessage() { return impl->copySelectedMessage(); }
bool TranscriptView::keyboardTextSelection() const { return impl->keyboardSelection; }
bool TranscriptView::textSelectionCommand(std::string_view command) {
    return impl->textSelectionCommand(command);
}
bool TranscriptView::messageReadable(const std::string &key) const {
    const auto *buffer = impl->current();
    if (!buffer || !impl->cache || impl->active != impl->pane.buffer)
        return false;
    const auto found = impl->cache->keys.find(key);
    return found != impl->cache->keys.end() && impl->readable(*buffer, found->second);
}
void TranscriptView::setMediaPreviewController(MediaPreviewController *controller) {
    if (impl->mediaController == controller)
        return;
    for (const auto &[id, retained] : impl->caches)
        impl->retireMedia(retained);
    for (auto &slot : impl->slots)
        if (slot.preview && slot.content) {
            slot.content->removeChild(slot.preview);
            slot.preview = nullptr;
        }
    impl->mediaController = controller;
    invalidateMediaPreviews();
}
void TranscriptView::invalidateMediaPreviews() {
    for (auto &[buffer, cache] : impl->caches)
        for (auto &row : cache.rows)
            row.measured = false;
    markLayoutDirty();
}
void TranscriptView::clearTextSelection() { impl->clearTextSelection(); }
void TranscriptView::beforeBufferRename(std::string_view oldId, std::string_view newId) {
    impl->beforeBufferRename(oldId, newId);
}
void TranscriptView::remapBuffer(std::string_view oldId, std::string_view newId) {
    impl->remapBuffer(oldId, newId);
}
void TranscriptView::setReadEligible(bool eligible) {
    eligible = eligible && !(impl->game && impl->game->playing()) &&
               !(impl->gamePresent && impl->gameBank->retains(impl->pane.buffer));
    // A hidden pane can resume with recent arrivals still in its unobserved tail.
    if (eligible && !impl->readEligible && impl->cache)
        impl->breachAfter = impl->model.now;
    if (!eligible)
        impl->breachRow = 0;
    impl->readEligible = eligible;
    if (!eligible)
        for (const Node *node = this; node; node = node->parent())
            if (!node->visible()) {
                impl->cancelAutoscroll();
                impl->resetScrollbar();
                impl->resetTypingMotion();
                impl->closeTypingList();
                impl->cancelFocusReveal();
                impl->excludeRows();
                break;
            }
}
void TranscriptView::setWindowActive(bool active) {
    if (!active)
        impl->cancelAutoscroll();
    if (impl->windowActive != active) {
        impl->windowActive = active;
        markLayoutDirty();
    }
}
void TranscriptView::setContextInset(float replyInset) {
    if (impl->replyInset == replyInset)
        return;
    impl->replyInset = replyInset;
    markLayoutDirty();
}
void TranscriptView::doLayout(Renderer &renderer) { impl->layout(renderer); }
LayoutSize TranscriptView::doMeasure(Renderer &, const LayoutConstraints &constraints) {
    return constraints.constrain({width(), height()});
}
void TranscriptView::doArrange(Renderer &renderer, const LayoutRect &rect) {
    setPosition(rect.x, rect.y);
    setSize(rect.width, rect.height);
    impl->layout(renderer);
}
} // namespace blast
