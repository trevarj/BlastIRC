#include "activity.hpp"
#include "model.hpp"
#include "ui/logic.hpp"

#include <algorithm>
#include <array>
#include <gio/gio.h>
#include <nlohmann/json.hpp>
#include <unistd.h>

namespace blast {
namespace {
bool eligible(const Model &model, const Buffer &buffer) {
    return !buffer.archived && !buffer.server.empty() && !buffer.target.empty() &&
           (buffer.kind == "channel" ||
            (buffer.kind == "query" && !isFool(model, buffer.server, buffer.target))) &&
           effectiveNotificationLevel(model.settings, buffer) != NotificationLevel::Muted;
}

template <typename Visit>
void forEachTrayMention(const Model &model, const Buffer &buffer, Visit visit) {
    if (buffer.kind != "channel" && buffer.kind != "query")
        return;
    ui_logic::forEachUnreadMention(
        model, buffer, ui_logic::retainedMentionRows(model, buffer), [&](const Message &message) {
            if (!message.deleted && !message.nick.empty() && !message.id.empty())
                visit(message);
            return true;
        });
}

auto mentionOrder(std::string_view buffer, const Message &message) {
    const auto time = irc::parseTimestampParts(message.time);
    return std::tuple(message.orderingTimestamp > 0 ? message.orderingTimestamp : message.timestamp,
                      time ? time->nanoseconds : 0, message.storageSequence, message.arrival,
                      buffer, std::string_view(message.id));
}

std::string plain(std::string_view value, size_t limit) {
    std::string text;
    for (size_t i = 0; i < value.size() && text.size() < limit;) {
        const auto c = g_utf8_get_char_validated(value.data() + i, value.size() - i);
        if (c == gunichar(-1) || c == gunichar(-2)) {
            ++i;
            continue;
        }
        const auto end = ui_logic::next(value, i);
        if (c == 3 || c == 4) {
            i = end;
            const auto code = c == 3 ? ui_logic::colorNumber : ui_logic::hexColor;
            if (code(value, i) && i < value.size() && value[i] == ',') {
                auto background = i + 1;
                if (code(value, background))
                    i = background;
            }
            continue;
        }
        if (g_unichar_isspace(c))
            text += ' ';
        else if (g_unichar_isprint(c) && g_unichar_type(c) != G_UNICODE_FORMAT)
            text += value.substr(i, end - i);
        i = end;
        if (text.size() >= limit && i < value.size())
            text += "…";
    }
    return text;
}

std::string targetToken() {
    auto *uuid = g_uuid_string_random();
    std::string token(uuid);
    g_free(uuid);
    return token;
}

int64_t excerptTime(const Message &message) {
    // Match the transcript: the normalized message timestamp takes precedence.
    constexpr int64_t lastSecond = 253402300799; // End of year 9999.
    if (message.timestamp > 0 && message.timestamp <= lastSecond)
        return message.timestamp;
    const auto parsed = irc::parseTimestampParts(message.time);
    return parsed && parsed->seconds > 0 && parsed->seconds <= lastSecond ? parsed->seconds : 0;
}

using PreviewRows = std::array<const Message *, 3>;

PreviewRows previewRows(const Model &model, const Buffer &buffer) {
    PreviewRows rows{};
    auto slot = rows.end();
    int remaining = buffer.unread;
    if (remaining <= 0)
        return rows;
    auto read = loadedMessageReadPosition(buffer, buffer.readMarker);
    if (!read && buffer.readKey)
        read = MessageReadPosition{*buffer.readKey, std::numeric_limits<size_t>::max()};
    for (size_t i = buffer.messages.size(); i > 0 && remaining > 0; --i) {
        const auto &m = buffer.messages[i - 1];
        if (read && !afterMessageReadPosition(m, i - 1, *read))
            continue;
        if (!countsMessageUnread(model, buffer, m))
            continue;
        --remaining;
        const bool legacyUnread = m.previewOrigin == PreviewOrigin::Legacy && read &&
                                  m.storageSequence > 0 && m.activity == ActivityKind::None;
        if ((m.previewOrigin != PreviewOrigin::Chat && !legacyUnread) || m.deleted || m.pending ||
            m.nick.empty() || m.id.empty() || !m.sourceBuffer.empty() ||
            isFool(model, buffer.server, m.nick))
            continue;
        *--slot = &m;
        if (slot == rows.begin())
            break;
    }
    return rows;
}
} // namespace

int DesktopActivity::mentions(const Model &model, const Buffer &buffer) {
    int count = 0;
    forEachTrayMention(model, buffer, [&](const Message &) { ++count; });
    return count;
}

bool DesktopActivity::jumpToNextMention(Model &model) {
    using Order = decltype(mentionOrder({}, std::declval<const Message &>()));
    struct Candidate {
        Order order;
        const Buffer *buffer;
        const Message *message;
    };
    std::optional<Order> after;
    if (const auto *last = sourceMessage(model, lastMentionBuffer, lastMentionMessage))
        after = mentionOrder(lastMentionBuffer, *last);
    std::optional<Candidate> first, next;
    for (const auto &[id, buffer] : model.buffers)
        forEachTrayMention(model, buffer, [&](const Message &message) {
            const Candidate candidate{mentionOrder(id, message), &buffer, &message};
            if (!first || candidate.order < first->order)
                first = candidate;
            if (after && *after < candidate.order && (!next || candidate.order < next->order))
                next = candidate;
        });
    const auto &target = next ? next : first;
    if (!target)
        return false;
    lastMentionBuffer = target->buffer->id;
    lastMentionMessage = target->message->id;
    model.actions.push_back({"source-jump", lastMentionBuffer, lastMentionMessage, {}});
    return true;
}

std::string DesktopActivity::snapshot(const Model &model, const std::string &session,
                                      bool unlocked) {
    struct Chat {
        const Buffer *buffer;
        int mentions;
    };
    std::vector<Chat> chats;
    int unread = 0, highlights = 0, markable = 0;
    for (const auto &[id, buffer] : model.buffers) {
        if (buffer.unread > 0 && inReadAllScope(buffer))
            ++markable;
        const int count = mentions(model, buffer);
        highlights += count;
        if (!eligible(model, buffer) || (buffer.unread <= 0 && !count))
            continue;
        unread += buffer.unread;
        chats.push_back({&buffer, count});
    }
    std::ranges::sort(chats, [](const Chat &a, const Chat &b) {
        if (bool(a.mentions) != bool(b.mentions))
            return a.mentions > 0;
        if (a.buffer->kind != b.buffer->kind)
            return a.buffer->kind == "query";
        return chatActivityBefore(*a.buffer, *b.buffer);
    });
    const auto availability = !model.settings.activityPreviews ? "disabled"
                              : unlocked                       ? "available"
                                                               : "unavailable";
    const nlohmann::json summary{{"v", 1},
                                 {"session", session},
                                 {"total", chats.size()},
                                 {"unread", unread},
                                 {"mentions", highlights},
                                 {"previewAvailability", availability},
                                 {"readAll",
                                  {{"chats", markable},
                                   {"requestId", model.readAllResult.requestId},
                                   {"success", model.readAllResult.success}}}};
    auto result = summary.dump();
    result.pop_back();
    result += ",\"chats\":[";
    decltype(targets) next;
    decltype(lineTargets) nextLineTargets;
    if (previewSession != session) {
        previewSession = session;
        lineTargets.clear();
    }
    for (const auto &[buffer, count] : chats) {
        auto &id = targets[buffer->id];
        if (id.empty())
            id = targetToken();
        const bool direct = buffer->kind == "query";
        const auto name = serverDisplayName(model, buffer->server);
        const auto preview = !direct && model.settings.activityPreviews && unlocked
                                 ? previewRows(model, *buffer)
                                 : PreviewRows{};
        std::vector<std::string> lines, tokens;
        std::vector<int64_t> times;
        for (const auto *message : preview) {
            if (!message)
                continue;
            lines.push_back(plain(message->nick, 36) + (message->action ? " " : ": ") +
                            plain(message->text, 120));
            times.push_back(excerptTime(*message));
            const auto prior = lineTargets.find({buffer->id, message->id});
            tokens.push_back(prior != lineTargets.end() ? prior->second : targetToken());
        }
        const auto &path = buffer->avatarPath;
        const bool cached = model.settings.avatars && path.starts_with('/') &&
                            path.size() <= 1024 &&
                            g_utf8_validate(path.c_str(), path.size(), nullptr);
        nlohmann::json row{{"id", id},
                           {"title", plain(buffer->target, 96)},
                           {"network", plain(name == "Network" ? buffer->server : name, 80)},
                           {"direct", direct},
                           {"unread", buffer->unread},
                           {"mentions", count},
                           {"lines", std::move(lines)},
                           {"avatar", cached ? path : ""}};
        if (!tokens.empty()) {
            row["lineTimes"] = std::move(times);
            row["lineTargets"] = tokens;
        }
        const auto chat = row.dump();
        if (result.size() + chat.size() + 3 > 60 * 1024 || next.size() >= 128)
            break;
        if (!next.empty())
            result += ',';
        result += chat;
        next.insert(targets.extract(buffer->id));
        auto token = tokens.begin();
        for (const auto *message : preview)
            if (message)
                nextLineTargets.emplace(std::pair{buffer->id, message->id}, std::move(*token++));
    }
    targets.swap(next);
    lineTargets.swap(nextLineTargets);
    result += "]}";
    return result;
}

std::string DesktopActivity::target(const Model &model, const std::string &id) const {
    for (const auto &[key, token] : targets) {
        if (token != id)
            continue;
        const auto it = model.buffers.find(key);
        if (it != model.buffers.end() && eligible(model, it->second) &&
            (it->second.unread > 0 || mentions(model, it->second)))
            return key;
    }
    return {};
}

bool DesktopActivity::jumpToPreview(Model &model, const std::string &session, const std::string &id,
                                    bool unlocked) const {
    if (!unlocked || !model.settings.activityPreviews || session != previewSession)
        return false;
    for (const auto &[source, token] : lineTargets) {
        if (token != id)
            continue;
        const auto &[buffer, message] = source;
        const auto found = model.buffers.find(buffer);
        if (found == model.buffers.end() || found->second.kind != "channel" ||
            !eligible(model, found->second))
            return false;
        for (const auto *row : previewRows(model, found->second))
            if (row && row->id == message) {
                model.actions.push_back({"source-jump", buffer, message, {}});
                return true;
            }
        return false;
    }
    return false;
}

bool desktopUnlocked() {
    static std::unique_ptr<GDBusProxy, decltype(&g_object_unref)> session(nullptr, g_object_unref);
    static bool requested = false;
    if (!requested) {
        requested = true;
        static const auto resolved = [](GObject *source, GAsyncResult *result, gpointer) {
            auto *bus = G_DBUS_CONNECTION(source);
            auto *reply = g_dbus_connection_call_finish(bus, result, nullptr);
            if (!reply)
                return;
            const char *path;
            g_variant_get(reply, "(&o)", &path);
            g_dbus_proxy_new(
                bus, G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START, nullptr, "org.freedesktop.login1", path,
                "org.freedesktop.login1.Session", nullptr,
                [](GObject *, GAsyncResult *result, gpointer) {
                    session.reset(g_dbus_proxy_new_finish(result, nullptr));
                },
                nullptr);
            g_variant_unref(reply);
        };
        g_bus_get(
            G_BUS_TYPE_SYSTEM, nullptr,
            [](GObject *, GAsyncResult *result, gpointer) {
                auto *bus = g_bus_get_finish(result, nullptr);
                if (!bus)
                    return;
                g_dbus_connection_set_exit_on_close(bus, false);
                const char *id = g_getenv("XDG_SESSION_ID");
                g_dbus_connection_call(
                    bus, "org.freedesktop.login1", "/org/freedesktop/login1",
                    "org.freedesktop.login1.Manager", id && *id ? "GetSession" : "GetSessionByPID",
                    id && *id ? g_variant_new("(s)", id) : g_variant_new("(u)", guint32(getpid())),
                    G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 1500, nullptr, resolved,
                    nullptr);
                g_object_unref(bus);
            },
            nullptr);
    }
    if (!session || g_dbus_connection_is_closed(g_dbus_proxy_get_connection(session.get())))
        return false;
    const auto matches = [](const char *name, bool value) {
        auto *property = g_dbus_proxy_get_cached_property(session.get(), name);
        if (!property)
            return false;
        const bool match = g_variant_is_of_type(property, G_VARIANT_TYPE_BOOLEAN) &&
                           bool(g_variant_get_boolean(property)) == value;
        g_variant_unref(property);
        return match;
    };
    return matches("Active", true) && matches("LockedHint", false);
}
} // namespace blast
