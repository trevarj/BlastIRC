#include "protocol.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <utility>

namespace blast::irc {
namespace {

constexpr std::size_t minimumCoreLimit = 510;
constexpr std::size_t maximumCoreLimit = incomingCoreLimit;
constexpr std::size_t incomingTagLimit = 8191;
constexpr std::size_t outgoingTagLimit = 4096; // 4094 tag-data bytes plus '@' and space.

bool letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

bool digit(char c) { return c >= '0' && c <= '9'; }

char upper(char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; }

bool framing(std::string_view value) {
    return value.find_first_of(std::string_view("\r\n\0", 3)) != std::string_view::npos;
}

bool token(std::string_view value) {
    if (value.empty())
        return false;
    for (unsigned char c : value) {
        if (c <= ' ' || c == 127)
            return false;
    }
    return true;
}

bool commandValid(std::string_view value) {
    if (value.empty())
        return false;
    bool letters = true;
    bool numeric = value.size() == 3;
    for (char c : value) {
        letters = letters && letter(c);
        numeric = numeric && digit(c);
    }
    return letters || numeric;
}

bool tagKeyValid(std::string_view key) {
    if (key.starts_with('+'))
        key.remove_prefix(1);
    const auto slash = key.find('/');
    if (slash != std::string_view::npos) {
        const auto vendor = key.substr(0, slash);
        if (vendor.empty())
            return false;
        for (char c : vendor) {
            if (!letter(c) && !digit(c) && c != '-' && c != '.')
                return false;
        }
        key.remove_prefix(slash + 1);
    }
    if (key.empty())
        return false;
    for (char c : key) {
        if (!letter(c) && !digit(c) && c != '-')
            return false;
    }
    return true;
}

bool targetCommand(std::string_view command) {
    const auto matches = [&](std::string_view candidate) {
        if (command.size() != candidate.size())
            return false;
        for (std::size_t i = 0; i < command.size(); ++i) {
            if (upper(command[i]) != candidate[i])
                return false;
        }
        return true;
    };
    return matches("PRIVMSG") || matches("NOTICE") || matches("TAGMSG") || matches("JOIN") ||
           matches("PART") || matches("KICK") || matches("MODE") || matches("TOPIC") ||
           matches("INVITE") || matches("NICK");
}

bool targetValid(std::string_view value) {
    if (!token(value) || value.front() == ':' || value.find('\a') != std::string_view::npos)
        return false;
    // Commas separate targets; an empty element cannot identify a recipient.
    return value.front() != ',' && value.back() != ',' &&
           value.find(",,") == std::string_view::npos;
}

std::size_t escapedSize(std::string_view value) {
    std::size_t size = value.size();
    for (char c : value) {
        if (c == ';' || c == ' ' || c == '\r' || c == '\n' || c == '\\')
            ++size;
    }
    return size;
}

void appendEscaped(std::string &result, std::string_view value) {
    for (char c : value) {
        switch (c) {
        case ';':
            result += "\\:";
            break;
        case ' ':
            result += "\\s";
            break;
        case '\r':
            result += "\\r";
            break;
        case '\n':
            result += "\\n";
            break;
        case '\\':
            result += "\\\\";
            break;
        default:
            result += c;
            break;
        }
    }
}

void spaces(std::string_view &value) {
    const auto first = value.find_first_not_of(' ');
    value.remove_prefix(first == std::string_view::npos ? value.size() : first);
}

std::string_view takeToken(std::string_view &value) {
    const auto end = value.find(' ');
    const auto result = value.substr(0, end);
    value.remove_prefix(end == std::string_view::npos ? value.size() : end);
    spaces(value);
    return result;
}

bool trailing(std::string_view value) {
    return value.empty() || value.front() == ':' || value.find(' ') != std::string_view::npos;
}

bool linkChannelText(std::string_view text) {
    while (!text.empty()) {
        const auto first = static_cast<unsigned char>(text.front());
        const int length = first < 0x80 ? 1 : first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
        if ((first >= 0x80 && first < 0xc2) || first > 0xf4 ||
            text.size() < static_cast<std::size_t>(length))
            return false;
        unsigned value = first & (length == 1 ? 0x7f : (0x7f >> length));
        for (int i = 1; i < length; ++i) {
            const auto next = static_cast<unsigned char>(text[i]);
            if ((next & 0xc0) != 0x80)
                return false;
            value = (value << 6) | (next & 0x3f);
        }
        if ((length == 3 && value < 0x800) || (length == 4 && value < 0x10000) ||
            (value >= 0x80 && value <= 0x9f) || (value >= 0xd800 && value <= 0xdfff) ||
            (value >= 0x2028 && value <= 0x202e) || (value >= 0x2066 && value <= 0x2069) ||
            value > 0x10ffff)
            return false;
        text.remove_prefix(length);
    }
    return true;
}
} // namespace

std::string linkHostKey(std::string_view host) {
    if (host.ends_with('.'))
        host.remove_suffix(1);
    auto key = casefold(host, "ascii");
    if (key.find(':') != key.npos) {
        in6_addr address;
        char canonical[INET6_ADDRSTRLEN];
        if (inet_pton(AF_INET6, key.c_str(), &address) == 1 &&
            inet_ntop(AF_INET6, &address, canonical, sizeof(canonical)))
            key = canonical;
    }
    return key;
}

std::optional<LinkDestination> parseLink(std::string_view url) {
    const auto scheme = url.find("://");
    if (url.size() > ircLinkLimit || !token(url) || scheme == url.npos ||
        url.find_first_of("?\\") != url.npos)
        return std::nullopt;
    const auto name = casefold(url.substr(0, scheme), "ascii");
    if (name != "irc" && name != "ircs")
        return std::nullopt;
    url.remove_prefix(scheme + 3);
    const auto slash = url.find('/');
    auto authority = url.substr(0, slash);
    const bool tls = name == "ircs";
    LinkDestination result{{}, tls ? 6697 : 6667, tls, {}};
    std::string_view port;
    if (authority.starts_with('[')) {
        const auto close = authority.find(']');
        if (close == authority.npos)
            return std::nullopt;
        result.host = std::string(authority.substr(1, close - 1));
        in6_addr address;
        if (inet_pton(AF_INET6, result.host.c_str(), &address) != 1)
            return std::nullopt;
        char canonical[INET6_ADDRSTRLEN];
        if (!inet_ntop(AF_INET6, &address, canonical, sizeof(canonical)))
            return std::nullopt;
        result.host = canonical;
        port = authority.substr(close + 1);
    } else {
        const auto colon = authority.find(':');
        auto host = authority.substr(0, colon);
        if (host.ends_with('.'))
            host.remove_suffix(1);
        if (host.empty() || host.size() > 253 ||
            !std::ranges::all_of(host, [](char c) {
                return letter(c) || digit(c) || c == '.' || c == '-';
            }))
            return std::nullopt;
        result.host = casefold(host, "ascii");
        if (colon != authority.npos)
            port = authority.substr(colon);
    }
    if (!port.empty()) {
        if (!port.starts_with(':'))
            return std::nullopt;
        port.remove_prefix(1);
        const auto [end, error] = std::from_chars(port.data(), port.data() + port.size(),
                                                 result.port);
        if (error != std::errc{} || end != port.data() + port.size() || result.port < 1 ||
            result.port > 65535)
            return std::nullopt;
    }
    if (slash == url.npos || slash + 1 == url.size())
        return result;
    url.remove_prefix(slash + 1);
    for (;;) {
        const auto comma = url.find(',');
        const auto encoded = url.substr(0, comma);
        std::string channel;
        for (std::size_t i = 0; i < encoded.size(); ++i) {
            unsigned char c = encoded[i];
            if (c == '%') {
                if (encoded.size() - i < 3)
                    return std::nullopt;
                unsigned byte = 0;
                const auto [end, error] = std::from_chars(encoded.data() + i + 1,
                                                         encoded.data() + i + 3, byte, 16);
                if (error != std::errc{} || end != encoded.data() + i + 3)
                    return std::nullopt;
                c = static_cast<unsigned char>(byte);
                i += 2;
            }
            if (c <= 32 || c == 127 || std::string_view(",:/\\?").find(c) != url.npos)
                return std::nullopt;
            channel += static_cast<char>(c);
        }
        if (channel.empty() || !linkChannelText(channel) || result.channels.size() >= 16)
            return std::nullopt;
        if (std::string_view("#&+!").find(channel.front()) == url.npos) {
            if (!result.channels.empty())
                return std::nullopt;
            channel.insert(channel.begin(), '#');
        }
        if (channel.size() < 2 || channel.size() > 200)
            return std::nullopt;
        result.channels.push_back(std::move(channel));
        if (comma == url.npos)
            return result;
        url.remove_prefix(comma + 1);
    }
}

std::optional<WireMessage> parse(std::string_view line, std::size_t coreLimit) {
    if (coreLimit < minimumCoreLimit || coreLimit > maximumCoreLimit || line.empty() ||
        line.size() > incomingTagLimit + coreLimit || line.front() == ' ' || framing(line))
        return std::nullopt;
    WireMessage message;
    if (line.front() == '@') {
        const auto end = line.find(' ');
        if (end == std::string_view::npos || end + 1 > incomingTagLimit)
            return std::nullopt;
        auto tags = line.substr(1, end - 1);
        if (tags.empty())
            return std::nullopt;
        while (true) {
            const auto separator = tags.find(';');
            const auto tag = tags.substr(0, separator);
            const auto equals = tag.find('=');
            const auto key = tag.substr(0, equals);
            // IRCv3 requires opaque incoming keys, including future key syntax.
            // Empty entries carry no metadata, but must not discard the message.
            if (!key.empty()) {
                const auto value =
                    equals == std::string_view::npos ? std::string_view{} : tag.substr(equals + 1);
                message.tags.insert_or_assign(std::string(key), unescapeTag(value));
            }
            if (separator == std::string_view::npos)
                break;
            tags.remove_prefix(separator + 1);
        }
        line.remove_prefix(end + 1);
    }
    if (line.size() > coreLimit)
        return std::nullopt;
    // Extra separators after the first tag space still count toward the core limit.
    if (line.starts_with(' '))
        spaces(line);
    if (line.empty())
        return std::nullopt;
    if (line.front() == ':') {
        line.remove_prefix(1);
        const auto prefix = takeToken(line);
        if (!token(prefix) || line.empty())
            return std::nullopt;
        message.prefix = prefix;
    }
    const auto command = takeToken(line);
    if (!commandValid(command))
        return std::nullopt;
    message.command.reserve(command.size());
    for (char c : command)
        message.command += upper(c);
    while (!line.empty()) {
        if (message.params.size() == 15)
            return std::nullopt;
        if (line.front() == ':') {
            message.params.emplace_back(line.substr(1));
            break;
        }
        const auto param = takeToken(line);
        message.params.emplace_back(param);
    }
    if (targetCommand(message.command) && !message.params.empty() &&
        !targetValid(message.params.front()))
        return std::nullopt;
    return message;
}

std::string serialize(const WireMessage &message, std::size_t coreLimit) {
    const auto invalid = [] {
        throw std::invalid_argument("Invalid IRC wire message or size limit");
    };
    if (coreLimit < minimumCoreLimit || coreLimit > maximumCoreLimit ||
        !commandValid(message.command) || message.params.size() > 15 ||
        (!message.prefix.empty() && !token(message.prefix)))
        invalid();
    if (targetCommand(message.command) && !message.params.empty() &&
        !targetValid(message.params.front()))
        invalid();

    std::size_t coreSize = message.command.size();
    if (!message.prefix.empty()) {
        if (message.prefix.size() > coreLimit)
            invalid();
        coreSize += message.prefix.size() + 2;
    }
    for (std::size_t i = 0; i < message.params.size(); ++i) {
        const auto &param = message.params[i];
        if (framing(param) || param.size() > coreLimit ||
            (i + 1 < message.params.size() && trailing(param)))
            invalid();
        coreSize += 1 + param.size() + (i + 1 == message.params.size() && trailing(param) ? 1 : 0);
    }
    if (coreSize > coreLimit)
        invalid();

    std::size_t tagSize = message.tags.empty() ? 0 : 1;
    for (const auto &[key, value] : message.tags) {
        if (!tagKeyValid(key) || key.size() > outgoingTagLimit || value.size() > outgoingTagLimit ||
            value.find('\0') != std::string::npos)
            invalid();
        // Each entry accounts for its following semicolon, or the final space.
        tagSize += key.size() + 1 + (value.empty() ? 0 : 1 + escapedSize(value));
        if (tagSize > outgoingTagLimit)
            invalid();
    }

    std::string result;
    result.reserve(tagSize + coreSize);
    if (!message.tags.empty()) {
        result += '@';
        for (const auto &[key, value] : message.tags) {
            result += key;
            if (!value.empty()) {
                result += '=';
                appendEscaped(result, value);
            }
            result += ';';
        }
        result.back() = ' ';
    }
    if (!message.prefix.empty()) {
        result += ':';
        result += message.prefix;
        result += ' ';
    }
    for (char c : message.command)
        result += upper(c);
    for (std::size_t i = 0; i < message.params.size(); ++i) {
        result += ' ';
        if (i + 1 == message.params.size() && trailing(message.params[i]))
            result += ':';
        result += message.params[i];
    }
    return result;
}

std::size_t retainedBytes(const WireMessage &message) {
    std::size_t bytes = sizeof(WireMessage) + message.prefix.capacity() + 1 +
                        message.command.capacity() + 1 +
                        message.params.capacity() * sizeof(std::string);
    for (const auto &param : message.params)
        bytes += param.capacity() + 1;
    for (const auto &[key, value] : message.tags) {
        bytes += sizeof(decltype(message.tags)::value_type) + 4 * sizeof(void *) + key.capacity() +
                 1 + value.capacity() + 1;
    }
    return bytes;
}
bool validNickname(std::string_view value) noexcept {
    return token(value) && value.size() <= 505 && value.front() != '$' &&
           value.find_first_of(",:#&*?!@") == std::string_view::npos;
}

std::string escapeTag(std::string_view value) {
    std::string result;
    result.reserve(escapedSize(value));
    appendEscaped(result, value);
    return result;
}

std::string unescapeTag(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        char c = value[i];
        if (c == '\\') {
            if (++i == value.size())
                break;
            switch (value[i]) {
            case ':':
                c = ';';
                break;
            case 's':
                c = ' ';
                break;
            case 'r':
                c = '\r';
                break;
            case 'n':
                c = '\n';
                break;
            default:
                c = value[i];
                break;
            }
        }
        result += c;
    }
    return result;
}

ReactionTag reactionTag(const std::map<std::string, std::string> &tags) {
    for (const auto *name : {"+draft/unreact", "+unreact", "draft/unreact", "unreact"})
        if (const auto found = tags.find(name); found != tags.end() && !found->second.empty())
            return {found->second, true};
    for (const auto *name : {"+draft/react", "+react", "draft/react", "react"})
        if (const auto found = tags.find(name); found != tags.end() && !found->second.empty())
            return {found->second, false};
    return {};
}

std::optional<Timestamp> parseTimestampParts(std::string_view value) {
    if (value.size() < 20 || value[4] != '-' || value[7] != '-' ||
        (value[10] != 'T' && value[10] != 't') || value[13] != ':' || value[16] != ':')
        return std::nullopt;
    const auto number = [&](std::size_t start, std::size_t count) {
        int result = 0;
        for (std::size_t i = start; i < start + count; ++i) {
            if (!digit(value[i]))
                return -1;
            result = result * 10 + value[i] - '0';
        }
        return result;
    };
    const int year = number(0, 4), month = number(5, 2), day = number(8, 2);
    const int hour = number(11, 2), minute = number(14, 2), second = number(17, 2);
    if (year < 1 || month < 1 || day < 1 || hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
        second < 0 || second > 60)
        return std::nullopt;
    const std::chrono::year_month_day date{std::chrono::year{year},
                                           std::chrono::month{static_cast<unsigned>(month)},
                                           std::chrono::day{static_cast<unsigned>(day)}};
    if (!date.ok())
        return std::nullopt;
    std::size_t pos = 19;
    int nanoseconds = 0, digits = 0;
    if (value[pos] == '.') {
        const auto start = ++pos;
        while (pos < value.size() && digit(value[pos])) {
            if (digits < 9)
                nanoseconds = nanoseconds * 10 + value[pos] - '0';
            ++digits;
            ++pos;
        }
        if (pos == start || pos == value.size())
            return std::nullopt;
    }
    for (; digits < 9; ++digits)
        nanoseconds *= 10;
    int offset = 0;
    if (value[pos] == 'Z' || value[pos] == 'z') {
        if (pos + 1 != value.size())
            return std::nullopt;
    } else {
        if ((value[pos] != '+' && value[pos] != '-') || value.size() - pos != 6 ||
            value[pos + 3] != ':')
            return std::nullopt;
        const int hours = number(pos + 1, 2), minutes = number(pos + 4, 2);
        if (hours < 0 || hours > 23 || minutes < 0 || minutes > 59)
            return std::nullopt;
        offset = (hours * 60 + minutes) * 60 * (value[pos] == '+' ? 1 : -1);
    }
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::sys_days{date}.time_since_epoch())
                             .count() +
                         hour * 3600 + minute * 60 + second - offset;
    if (second == 60) {
        // ponytail: check the UTC boundary, not an IERS leap-second table.
        const std::chrono::seconds nextSecond{seconds};
        const auto nextDay = std::chrono::floor<std::chrono::days>(nextSecond);
        if (nextSecond != nextDay ||
            std::chrono::year_month_day{std::chrono::sys_days{nextDay}}.day() !=
                std::chrono::day{1})
            return std::nullopt;
        // Unix time has no leap second; use the last instant before UTC midnight.
        return Timestamp{seconds - 1, 999999999};
    }
    return Timestamp{seconds, nanoseconds};
}

std::optional<int64_t> parseTimestamp(std::string_view value) {
    const auto parsed = parseTimestampParts(value);
    return parsed ? std::optional<int64_t>{parsed->seconds} : std::nullopt;
}

std::string timestampNow() {
    using namespace std::chrono;
    const auto now = floor<seconds>(system_clock::now());
    const auto days = floor<std::chrono::days>(now);
    const year_month_day date{days};
    const hh_mm_ss time{now - days};
    char text[32];
    std::snprintf(text, sizeof(text), "%04d-%02u-%02uT%02lld:%02lld:%02lldZ",
                  static_cast<int>(date.year()), static_cast<unsigned>(date.month()),
                  static_cast<unsigned>(date.day()), static_cast<long long>(time.hours().count()),
                  static_cast<long long>(time.minutes().count()),
                  static_cast<long long>(time.seconds().count()));
    return text;
}

std::string prefixNick(std::string_view prefix) {
    return std::string(prefix.substr(0, prefix.find_first_of("!@")));
}

} // namespace blast::irc
