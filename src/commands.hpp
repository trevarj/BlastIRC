#pragma once
#include <array>
#include <string>
#include <string_view>

namespace blast {
struct CommandInfo {
    std::string_view name, description, usage;
    bool client;
};
inline constexpr std::array commandCatalog{
    CommandInfo{"connect", "Connect a server", "[server]", true},
    CommandInfo{"disconnect", "Disconnect this server", "", true},
    CommandInfo{"clear", "Clear this buffer", "", true},
    CommandInfo{"aquarium", "Aquarium Creator — aquarium and Glassfall sandbox", "", true},
    CommandInfo{"fuse-climb", "Play Fuse Climb locally in this channel", "", true},
    CommandInfo{"fuse-jump", "Play Fuse Jump locally in this channel", "", true},
    CommandInfo{"halfpipe", "Night Shift: ride the snowboard halfpipe", "", true},
    CommandInfo{"bmx", "Signal Ridge: ride the BMX trail", "", true},
    CommandInfo{"doom", "Doom: start a new game of Relay Below", "", true},
    CommandInfo{"breakout", "Blast Breakout — play Brick Breaker in this channel", "", true},
    CommandInfo{"messagestyle", "Change conversation display", "[default|bubbles|irc|stacked]",
                true},
    CommandInfo{"quit", "Quit BlastIRC", "[reason]", true},
    CommandInfo{"me", "Send an action", "action", true},
    CommandInfo{"format", "Send one message with typed formatting", "message", true},
    CommandInfo{"plain", "Send one message without typed formatting", "message", true},
    CommandInfo{"msg", "Open a query and optionally send", "nick [message]", true},
    CommandInfo{"query", "Open a query and optionally send", "nick [message]", true},
    CommandInfo{"dcc", "Review or send direct file transfers", "[send [-secure] [-passive] [nick]]",
                true},
    CommandInfo{"bouncer", "Select a discovered Soju network", "[bind] network-id", true},
    CommandInfo{"join", "Join channels", "#channel[,#channel] [keys]", true},
    CommandInfo{"part", "Leave a channel", "[#channel] [reason]", true},
    CommandInfo{"kick", "Remove someone from a channel", "[#channel] nick [reason]", true},
    CommandInfo{"op", "Grant operator or request your own operator status", "[#channel] [nick]",
                true},
    CommandInfo{"deop", "Remove operator status", "[#channel] [nick]", true},
    CommandInfo{"halfop", "Grant half-operator status", "[#channel] [nick]", true},
    CommandInfo{"dehalfop", "Remove half-operator status", "[#channel] [nick]", true},
    CommandInfo{"voice", "Grant voice", "[#channel] [nick]", true},
    CommandInfo{"devoice", "Remove voice", "[#channel] [nick]", true},
    CommandInfo{"requestop", "Request operator from channel services", "[#channel] [service]",
                true},
    CommandInfo{"channeltools", "Open channel tools", "[#channel]", true},
    CommandInfo{"ban", "List bans or add an explicit mask", "[#channel] [mask]", true},
    CommandInfo{"unban", "Remove an explicit ban mask", "[#channel] mask", true},
    CommandInfo{"quiet", "Quiet an explicit mask when supported", "[#channel] mask", true},
    CommandInfo{"unquiet", "Remove an explicit quiet mask", "[#channel] mask", true},
    CommandInfo{"kickban", "Request a ban then kick (not atomic)", "[#channel] nick mask [reason]",
                true},
    CommandInfo{"invite", "Invite a nickname", "nick [#channel]", true},
    CommandInfo{"nick", "Change your nickname", "newnick", true},
    CommandInfo{"away", "Set or clear away status", "[reason]", true},
    CommandInfo{"whois", "Look up a nickname", "[nick]", true},
    CommandInfo{"raw", "Send an IRC command", "command", true},
    CommandInfo{"quote", "Send an IRC command", "command", true},
    CommandInfo{"who", "List matching users", "[mask]", false},
    CommandInfo{"names", "List channel members", "[channels]", false},
    CommandInfo{"list", "Open the channel directory", "[channels]", true},
    CommandInfo{"mode", "Inspect or change modes", "target [modes [arguments]]", false},
    CommandInfo{"topic", "Inspect or change a topic", "channel [topic]", false},
    CommandInfo{"search", "Search server history", "target query", false},
};
inline std::string_view commandWord(std::string_view &text) {
    const auto start = text.find_first_not_of(" \t");
    if (start == text.npos) {
        text = {};
        return {};
    }
    text.remove_prefix(start);
    const auto end = text.find_first_of(" \t");
    auto result = text.substr(0, end);
    text = end == text.npos ? std::string_view{} : text.substr(end + 1);
    return result;
}
inline bool commandEqual(std::string_view a, std::string_view b) {
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        auto c = a[i];
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        if (c != b[i])
            return false;
    }
    return true;
}
inline std::string_view furnaceCommand(std::string_view command) {
    if (commandEqual(command, "glassfall"))
        return "aquarium";
    for (std::string_view name : {"aquarium", "fuse-climb", "fuse-jump", "breakout"})
        if (commandEqual(command, name))
            return name;
    return {};
}
inline std::string_view localGameCommand(std::string_view command) {
    for (std::string_view name : {"halfpipe", "bmx", "doom"})
        if (commandEqual(command, name))
            return name;
    return furnaceCommand(command);
}
enum class CommandArgument { None, Channel, Nick, Bouncer, Network };
struct CommandCompletion {
    std::size_t begin = 0, end = 0;
    CommandArgument argument = CommandArgument::None;
    std::string_view hint;
    char separator = ' ';
};
inline CommandCompletion commandArgument(std::string_view input, std::size_t caret) {
    const auto nameEnd = input.find_first_of(" \t");
    if (!input.starts_with('/') || nameEnd == input.npos || caret <= nameEnd ||
        caret > input.size() || input.find_first_of("\r\n") != input.npos)
        return {};
    const auto name = input.substr(1, nameEnd - 1);
    auto begin = nameEnd + 1;
    std::string_view first;
    std::size_t index = 0;
    for (;;) {
        while (begin < caret && (input[begin] == ' ' || input[begin] == '\t'))
            ++begin;
        auto end = input.find_first_of(" \t", begin);
        if (end == input.npos)
            end = input.size();
        if (caret <= end) {
            CommandCompletion result{begin, end, CommandArgument::None, {}, ' '};
            if (commandEqual(name, "join")) {
                if (index) {
                    if (index == 1)
                        result.hint = "[keys]";
                    return result;
                }
                result.argument = CommandArgument::Channel;
                result.hint = "#channel[,#channel]";
                const auto comma = input.substr(begin, caret - begin).rfind(',');
                if (comma != input.npos)
                    result.begin += comma + 1;
                const auto next = input.substr(caret, end - caret).find(',');
                if (next != input.npos)
                    result.end = caret + next;
                if (result.end != end)
                    result.separator = '\0';
            } else if (commandEqual(name, "msg") || commandEqual(name, "query") ||
                       commandEqual(name, "whois") || commandEqual(name, "invite")) {
                if (!index) {
                    result.argument = CommandArgument::Nick;
                    result.hint = "nick";
                } else if (commandEqual(name, "msg") || commandEqual(name, "query")) {
                    result.hint = "[message]";
                } else if (index == 1 && commandEqual(name, "invite")) {
                    result.argument = CommandArgument::Channel;
                    result.hint = "[#channel]";
                }
            } else if (commandEqual(name, "bouncer")) {
                if (!index) {
                    result.argument = CommandArgument::Bouncer;
                    result.hint = "[bind] network-id";
                } else if (index == 1 && commandEqual(first, "bind")) {
                    result.argument = CommandArgument::Network;
                    result.hint = "network-id";
                }
            } else if (commandEqual(name, "topic") || commandEqual(name, "names") ||
                       commandEqual(name, "part")) {
                if (!index) {
                    result.argument = CommandArgument::Channel;
                    result.hint = "#channel";
                } else if (commandEqual(name, "topic")) {
                    result.hint = "[topic]";
                } else if (commandEqual(name, "part")) {
                    result.hint = "[reason]";
                }
            } else if (commandEqual(name, "me")) {
                result.hint = "action";
            } else if (commandEqual(name, "format") || commandEqual(name, "plain")) {
                result.hint = "message";
            }
            return result;
        }
        if (!index)
            first = input.substr(begin, end - begin);
        ++index;
        begin = end + 1;
    }
}
// Only missing required input, never optional arguments or a restatement of typed text.
inline std::string_view missingCommandArguments(std::string_view input, std::string_view kind,
                                                std::string_view channelTypes = "#&+!") {
    if (input.starts_with('/'))
        input.remove_prefix(1);
    const auto name = commandWord(input);
    const auto first = commandWord(input);
    auto isChannel = [&](std::string_view value) {
        return !value.empty() && channelTypes.find(value.front()) != channelTypes.npos;
    };
    if (commandEqual(name, "me"))
        return first.empty() ? "action" : "";
    if (commandEqual(name, "format") || commandEqual(name, "plain"))
        return first.empty() ? "message" : "";
    if (commandEqual(name, "msg") || commandEqual(name, "query"))
        return first.empty() ? "nick" : "";
    if (commandEqual(name, "join"))
        return first.empty() ? "#channel[,#channel]" : "";
    if (commandEqual(name, "nick"))
        return first.empty() ? "newnick" : "";
    if (commandEqual(name, "raw") || commandEqual(name, "quote"))
        return first.empty() ? "command" : "";
    if (commandEqual(name, "whois"))
        return first.empty() && kind != "query" ? "nick" : "";
    if (commandEqual(name, "part"))
        return !isChannel(first) && kind != "channel" ? "#channel" : "";
    if (commandEqual(name, "kick")) {
        if (isChannel(first))
            return commandWord(input).empty() ? "nick" : "";
        if (kind != "channel")
            return first.empty() ? "#channel nick" : "#channel";
        return first.empty() ? "nick" : "";
    }
    if (commandEqual(name, "op") || commandEqual(name, "deop") || commandEqual(name, "halfop") ||
        commandEqual(name, "dehalfop") || commandEqual(name, "voice") ||
        commandEqual(name, "devoice") || commandEqual(name, "requestop") ||
        commandEqual(name, "channeltools") || commandEqual(name, "ban"))
        return kind != "channel" && !isChannel(first) ? "#channel" : "";
    if (commandEqual(name, "invite")) {
        if (isChannel(first))
            return commandWord(input).empty() ? "nick" : "";
        if (first.empty())
            return kind == "channel" ? "nick" : "nick #channel";
        return kind != "channel" && !isChannel(commandWord(input)) ? "#channel" : "";
    }
    if (commandEqual(name, "unban") || commandEqual(name, "quiet") ||
        commandEqual(name, "unquiet") || commandEqual(name, "kickban")) {
        const bool kickban = commandEqual(name, "kickban");
        auto target = first;
        if (isChannel(first))
            target = commandWord(input);
        else if (kind != "channel")
            return "#channel";
        if (target.empty())
            return kickban ? "nick mask" : "mask";
        return kickban && commandWord(input).empty() ? "mask" : "";
    }
    if (commandEqual(name, "bouncer"))
        return first.empty() || (commandEqual(first, "bind") && commandWord(input).empty())
                   ? "network-id"
                   : "";
    if (commandEqual(name, "mode"))
        return first.empty() ? "target" : "";
    if (commandEqual(name, "topic"))
        return first.empty() ? "channel" : "";
    if (commandEqual(name, "search"))
        return first.empty() ? "target query" : commandWord(input).empty() ? "query" : "";
    return {};
}
} // namespace blast
