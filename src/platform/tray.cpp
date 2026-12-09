#include "platform/tray.hpp"
#include "model.hpp"
#include "theme/theme.hpp"
#include "ui/logic.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <core/files/resource_paths.h>
#include <cstdint>
#include <gio/gio.h>
#include <optional>
#include <render/core/image_decoder.h>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace blast {
namespace {
constexpr auto itemPath = "/StatusNotifierItem";
constexpr auto itemInterface = "org.kde.StatusNotifierItem";
constexpr auto menuPath = "/MenuBar";
constexpr auto menuInterface = "com.canonical.dbusmenu";
constexpr auto watcherPath = "/StatusNotifierWatcher";
constexpr auto watcherInterface = "org.kde.StatusNotifierWatcher";
constexpr auto propertiesInterface = "org.freedesktop.DBus.Properties";
constexpr auto hostProperty = "IsStatusNotifierHostRegistered";
constexpr auto iconName = "io.github.trevarj.blastirc";
constexpr auto title = "BlastIRC";
constexpr auto noUnread = "No unread channels";
constexpr int watcherTimeoutMs = 1500;
constexpr gint64 activationTokenLifetime = 2 * G_TIME_SPAN_SECOND;
constexpr gint32 openId = 1, quitId = 2, mentionId = 3;
enum Badge { NoBadge, UnreadBadge, MentionBadge };

constexpr auto introspection = R"xml(
<node>
  <interface name="org.kde.StatusNotifierItem">
    <method name="ContextMenu"><arg type="i" direction="in"/><arg type="i" direction="in"/></method>
    <method name="Activate"><arg type="i" direction="in"/><arg type="i" direction="in"/></method>
    <method name="SecondaryActivate"><arg type="i" direction="in"/><arg type="i" direction="in"/></method>
    <method name="ProvideXdgActivationToken"><arg type="s" direction="in"/></method>
    <method name="Scroll"><arg type="i" direction="in"/><arg type="s" direction="in"/></method>
    <property name="Category" type="s" access="read"/>
    <property name="Id" type="s" access="read"/>
    <property name="Title" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="WindowId" type="u" access="read"/>
    <property name="IconName" type="s" access="read"/>
    <property name="IconPixmap" type="a(iiay)" access="read"/>
    <property name="OverlayIconName" type="s" access="read"/>
    <property name="OverlayIconPixmap" type="a(iiay)" access="read"/>
    <property name="AttentionIconName" type="s" access="read"/>
    <property name="AttentionIconPixmap" type="a(iiay)" access="read"/>
    <property name="AttentionMovieName" type="s" access="read"/>
    <property name="ToolTip" type="(sa(iiay)ss)" access="read"/>
    <property name="ItemIsMenu" type="b" access="read"/>
    <property name="Menu" type="o" access="read"/>
    <signal name="NewTitle"/>
    <signal name="NewIcon"/>
    <signal name="NewAttentionIcon"/>
    <signal name="NewOverlayIcon"/>
    <signal name="NewToolTip"/>
    <signal name="NewStatus"><arg type="s"/></signal>
  </interface>
  <interface name="com.canonical.dbusmenu">
    <method name="GetLayout">
      <arg type="i" direction="in"/><arg type="i" direction="in"/><arg type="as" direction="in"/>
      <arg type="u" direction="out"/><arg type="(ia{sv}av)" direction="out"/>
    </method>
    <method name="GetGroupProperties">
      <arg type="ai" direction="in"/><arg type="as" direction="in"/>
      <arg type="a(ia{sv})" direction="out"/>
    </method>
    <method name="GetProperty">
      <arg type="i" direction="in"/><arg type="s" direction="in"/><arg type="v" direction="out"/>
    </method>
    <method name="Event">
      <arg type="i" direction="in"/><arg type="s" direction="in"/>
      <arg type="v" direction="in"/><arg type="u" direction="in"/>
    </method>
    <method name="EventGroup"><arg type="a(isvu)" direction="in"/><arg type="ai" direction="out"/></method>
    <method name="AboutToShow"><arg type="i" direction="in"/><arg type="b" direction="out"/></method>
    <method name="AboutToShowGroup">
      <arg type="ai" direction="in"/><arg type="ai" direction="out"/><arg type="ai" direction="out"/>
    </method>
    <property name="Version" type="u" access="read"/>
    <property name="TextDirection" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="IconThemePath" type="as" access="read"/>
    <signal name="ItemsPropertiesUpdated"><arg type="a(ia{sv})"/><arg type="a(ias)"/></signal>
    <signal name="LayoutUpdated"><arg type="u"/><arg type="i"/></signal>
    <signal name="ItemActivationRequested"><arg type="i"/><arg type="u"/></signal>
  </interface>
</node>
)xml";

using Variant =
    std::unique_ptr<GVariant, decltype([](GVariant *value) { g_variant_unref(value); })>;

GVariant *emptyArray(const GVariantType *type) { return g_variant_new_array(type, nullptr, 0); }

bool lightTrayGlyph() {
    return readableTextColorForBackground(themeForegroundColor("surface")).r > .5f;
}

std::array<Variant, 3> loadPixmaps(bool light) {
    std::array<Variant, 3> pixmaps;
    auto image = loadImageFile(paths::assetPath("tray-icon.png").string(), 64);
    if (!image)
        return pixmaps;
    auto &pixels = image->rgba;
    const int width = image->width, height = image->height;
    const std::uint8_t shade = light ? 0xf5 : 0x24;
    for (std::size_t i = 0; i < pixels.size(); i += 4) {
        pixels[i] = pixels[i + 3];
        pixels[i + 1] = pixels[i + 2] = pixels[i + 3] = shade;
    }
    const auto pixmap = [width, height](const auto &argb) {
        auto *entry = g_variant_new(
            "(ii@ay)", width, height,
            g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, argb.data(), argb.size(), 1));
        return Variant(
            g_variant_ref_sink(g_variant_new_array(G_VARIANT_TYPE("(iiay)"), &entry, 1)));
    };
    pixmaps[NoBadge] = pixmap(pixels);

    using Rgb = std::array<int, 3>;
    const Rgb unread = light ? Rgb{0x17, 0x4e, 0xa6} : Rgb{0x78, 0xbd, 0xff};
    const Rgb mention = light ? Rgb{0xb4, 0x23, 0x2d} : Rgb{0xff, 0x78, 0x6e};
    constexpr int lettersLeft = 8, lettersTop = 17, lettersRight = 59, lettersBottom = 44;
    auto colored = pixels;
    for (const auto badge : {UnreadBadge, MentionBadge}) {
        const auto &ink = badge == MentionBadge ? mention : unread;
        for (int y = lettersTop; y < std::min(height, lettersBottom); ++y) {
            for (int x = lettersLeft; x < std::min(width, lettersRight); ++x) {
                const auto offset = 4 * (y * width + x);
                const int alpha = pixels[offset];
                colored[offset] = 0xff;
                for (std::size_t channel = 0; channel < ink.size(); ++channel) {
                    colored[offset + 1 + channel] =
                        (shade * alpha + ink[channel] * (255 - alpha) + 127) / 255;
                }
            }
        }
        pixmaps[badge] = pixmap(colored);
    }
    return pixmaps;
}

bool validItem(gint32 id) { return id == 0 || id == openId || id == quitId || id == mentionId; }

GVariant *menuProperty(gint32 id, std::string_view name, bool hasMention) {
    if (name == "label")
        return g_variant_new_string(id == openId      ? "Open BlastIRC"
                                    : id == quitId    ? "Quit BlastIRC"
                                    : id == mentionId ? "Jump to next mention"
                                                      : "");
    if (name == "children-display")
        return g_variant_new_string(id == 0 ? "submenu" : "");
    if (name == "type")
        return g_variant_new_string("standard");
    if (name == "enabled")
        return g_variant_new_boolean(id != mentionId || hasMention);
    if (name == "visible")
        return g_variant_new_boolean(true);
    return nullptr;
}

GVariant *menuProperties(gint32 id, GVariant *names, bool hasMention) {
    GVariantBuilder properties;
    g_variant_builder_init(&properties, G_VARIANT_TYPE("a{sv}"));
    for (auto name : {id == 0 ? "children-display" : "label", "enabled", "visible"}) {
        GVariantIter requested;
        g_variant_iter_init(&requested, names);
        bool include = g_variant_iter_n_children(&requested) == 0;
        const char *wanted;
        while (!include && g_variant_iter_next(&requested, "&s", &wanted))
            include = std::string_view(wanted) == name;
        if (include)
            g_variant_builder_add(&properties, "{sv}", name, menuProperty(id, name, hasMention));
    }
    return g_variant_builder_end(&properties);
}

GVariant *menuLayout(gint32 id, gint32 depth, GVariant *names, bool hasMention) {
    GVariantBuilder children;
    g_variant_builder_init(&children, G_VARIANT_TYPE("av"));
    if (id == 0 && depth != 0) {
        for (auto child : {openId, mentionId, quitId})
            g_variant_builder_add(&children, "v", menuLayout(child, 0, names, hasMention));
    }
    return g_variant_new("(i@a{sv}@av)", id, menuProperties(id, names, hasMention),
                         g_variant_builder_end(&children));
}

template <typename Visit>
void forEachTrayMention(const Model &model, const Buffer &buffer, Visit visit) {
    if (buffer.kind != "channel" && buffer.kind != "query")
        return;
    const auto display = effectiveFoolDisplay(model.settings, buffer.id, buffer.target);
    ui_logic::forEachUnreadMention(model, buffer, ui_logic::retainedMentionRows(model, buffer),
                                   [&](const Message &message) {
        if (!message.deleted && !message.nick.empty() && !message.id.empty() &&
            (display == FoolDisplay::Shown || display == FoolDisplay::Dimmed ||
             !isFool(model, buffer.server, message.nick)))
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

void appendCount(std::string &text, const Model &model, const Buffer &buffer, int count) {
    if (!text.empty())
        text += '\n';
    auto network = serverDisplayName(model, buffer.server);
    if (network == "Network" && !buffer.server.empty())
        network = buffer.server;
    text.append(buffer.target).append(" (").append(network);
    if (network != buffer.server && std::ranges::any_of(model.servers, [&](const auto &profile) {
            return profile.name != buffer.server &&
                   serverDisplayName(model, profile.name) == network;
        }))
        text.append(" / ").append(buffer.server);
    char digits[16];
    const auto end = std::to_chars(digits, digits + sizeof digits, count).ptr;
    text.append("): ").append(digits, end);
}

void invalidMenuArgument(GDBusMethodInvocation *call) {
    g_dbus_method_invocation_return_error_literal(call, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
                                                  "Unknown menu item or property");
}

struct Watcher : std::enable_shared_from_this<Watcher> {
    explicit Watcher(const char *owner) : owner(owner) {}

    std::string owner;
    unsigned hostRevision = 0;
    bool host = false, registered = false, registering = false;

    void setHost(GDBusConnection *bus, bool ready) {
        host = ready;
        if (!host || registered || registering)
            return;
        registering = true;
        g_dbus_connection_call(
            bus, owner.c_str(), watcherPath, watcherInterface, "RegisterStatusNotifierItem",
            g_variant_new("(s)", itemPath), G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_NONE,
            watcherTimeoutMs, nullptr,
            [](GObject *source, GAsyncResult *result, gpointer data) {
                std::unique_ptr<std::weak_ptr<Watcher>> target(
                    static_cast<std::weak_ptr<Watcher> *>(data));
                Variant reply(
                    g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, nullptr));
                if (auto watcher = target->lock()) {
                    watcher->registering = false;
                    watcher->registered = bool(reply);
                }
            },
            new std::weak_ptr<Watcher>(weak_from_this()));
    }

    void refreshHost(GDBusConnection *bus) {
        struct Query {
            std::weak_ptr<Watcher> watcher;
            unsigned revision;
        };
        g_dbus_connection_call(
            bus, owner.c_str(), watcherPath, propertiesInterface, "Get",
            g_variant_new("(ss)", watcherInterface, hostProperty), G_VARIANT_TYPE("(v)"),
            G_DBUS_CALL_FLAGS_NONE, watcherTimeoutMs, nullptr,
            [](GObject *source, GAsyncResult *result, gpointer data) {
                std::unique_ptr<Query> query(static_cast<Query *>(data));
                auto *connection = G_DBUS_CONNECTION(source);
                Variant reply(g_dbus_connection_call_finish(connection, result, nullptr));
                if (auto watcher = query->watcher.lock();
                    watcher && watcher->hostRevision == query->revision) {
                    GVariant *value = nullptr;
                    if (reply)
                        g_variant_get(reply.get(), "(v)", &value);
                    Variant ready(value);
                    watcher->setHost(
                        connection, ready &&
                                        g_variant_is_of_type(ready.get(), G_VARIANT_TYPE_BOOLEAN) &&
                                        g_variant_get_boolean(ready.get()));
                }
            },
            new Query{weak_from_this(), ++hostRevision});
    }
};
} // namespace

struct Tray::State {
    Model &model;
    std::function<void(std::string)> restore;
    std::function<void()> quit;
    GDBusConnection *bus = nullptr;
    guint itemObject = 0, menuObject = 0, nameWatch = 0, hostSignals = 0, hostProperties = 0;
    std::array<Variant, 3> pixmaps;
    Badge badge = NoBadge;
    bool lightGlyph = lightTrayGlyph();
    double nextUpdate = 0;
    std::shared_ptr<Watcher> watcher;
    std::string description = noUnread, escapedDescription = noUnread, nextDescription;
    std::string mentionDescription, lastMentionBuffer, lastMentionMessage;
    struct ActivationToken {
        std::string sender, value;
        gint64 expires;
    };
    std::optional<ActivationToken> activationToken;

    State(Model &model, std::function<void(std::string)> restore, std::function<void()> quit)
        : model(model), restore(std::move(restore)), quit(std::move(quit)) {
        bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
        if (!bus)
            return;
        g_dbus_connection_set_exit_on_close(bus, false);
        auto *node = g_dbus_node_info_new_for_xml(introspection, nullptr);
        if (!node)
            return;
        static const GDBusInterfaceVTable itemVtable{itemMethod, itemProperty, nullptr, {}};
        static const GDBusInterfaceVTable menuVtable{
            menuMethod, menuInterfaceProperty, nullptr, {}};
        itemObject = g_dbus_connection_register_object(
            bus, itemPath, g_dbus_node_info_lookup_interface(node, itemInterface), &itemVtable,
            this, nullptr, nullptr);
        menuObject = g_dbus_connection_register_object(
            bus, menuPath, g_dbus_node_info_lookup_interface(node, menuInterface), &menuVtable,
            this, nullptr, nullptr);
        g_dbus_node_info_unref(node);
        if (!itemObject || !menuObject)
            return;
        pixmaps = loadPixmaps(lightGlyph);
        hostSignals = g_dbus_connection_signal_subscribe(
            bus, watcherInterface, watcherInterface, nullptr, watcherPath, nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE, watcherSignal, this, nullptr);
        hostProperties = g_dbus_connection_signal_subscribe(
            bus, watcherInterface, propertiesInterface, "PropertiesChanged", watcherPath,
            watcherInterface, G_DBUS_SIGNAL_FLAGS_NONE, watcherSignal, this, nullptr);
        nameWatch = g_bus_watch_name_on_connection(
            bus, watcherInterface, G_BUS_NAME_WATCHER_FLAGS_NONE,
            [](GDBusConnection *connection, const gchar *, const gchar *owner, gpointer data) {
                auto &state = *static_cast<State *>(data);
                state.watcher = std::make_shared<Watcher>(owner);
                state.watcher->refreshHost(connection);
            },
            [](GDBusConnection *, const gchar *, gpointer data) {
                static_cast<State *>(data)->watcher.reset();
            },
            this, nullptr);
    }

    ~State() {
        if (!bus)
            return;
        if (nameWatch)
            g_bus_unwatch_name(nameWatch);
        if (hostSignals)
            g_dbus_connection_signal_unsubscribe(bus, hostSignals);
        if (hostProperties)
            g_dbus_connection_signal_unsubscribe(bus, hostProperties);
        if (itemObject)
            g_dbus_connection_unregister_object(bus, itemObject);
        if (menuObject)
            g_dbus_connection_unregister_object(bus, menuObject);
        g_object_unref(bus);
    }

    static void watcherSignal(GDBusConnection *bus, const gchar *sender, const gchar *,
                              const gchar *, const gchar *signal, GVariant *parameters,
                              gpointer data) {
        auto &watcher = static_cast<State *>(data)->watcher;
        if (!watcher || !sender || watcher->owner != sender)
            return;
        const std::string_view name(signal);
        if (name == "StatusNotifierHostRegistered" || name == "StatusNotifierHostUnregistered") {
            watcher->refreshHost(bus);
        } else if (name == "PropertiesChanged" &&
                   g_variant_is_of_type(parameters, G_VARIANT_TYPE("(sa{sv}as)"))) {
            Variant changed(g_variant_get_child_value(parameters, 1));
            gboolean ready;
            if (g_variant_lookup(changed.get(), hostProperty, "b", &ready)) {
                ++watcher->hostRevision;
                watcher->setHost(bus, ready);
                return;
            }
            Variant invalidated(g_variant_get_child_value(parameters, 2));
            GVariantIter names;
            g_variant_iter_init(&names, invalidated.get());
            const char *property;
            while (g_variant_iter_next(&names, "&s", &property)) {
                if (std::string_view(property) == hostProperty) {
                    watcher->refreshHost(bus);
                    break;
                }
            }
        }
    }

    static GVariant *itemProperty(GDBusConnection *, const gchar *, const gchar *, const gchar *,
                                  const gchar *property, GError **, gpointer data) {
        const auto &state = *static_cast<State *>(data);
        const std::string_view name(property);
        if (name == "Category")
            return g_variant_new_string("ApplicationStatus");
        if (name == "IconName")
            return g_variant_new_string(state.pixmaps[state.badge] ? "" : iconName);
        if (name == "Id")
            return g_variant_new_string(iconName);
        if (name == "Title")
            return g_variant_new_string(title);
        if (name == "Status")
            return g_variant_new_string("Active");
        if (name == "WindowId")
            return g_variant_new_uint32(0);
        if (name == "IconPixmap") {
            const auto &pixmap = state.pixmaps[state.badge];
            return pixmap ? g_variant_ref(pixmap.get()) : emptyArray(G_VARIANT_TYPE("(iiay)"));
        }
        if (name == "ToolTip") {
            const auto &pixmap = state.pixmaps[NoBadge];
            return g_variant_new("(s@a(iiay)ss)", pixmap ? "" : iconName,
                                 pixmap ? pixmap.get() : emptyArray(G_VARIANT_TYPE("(iiay)")),
                                 title, state.escapedDescription.c_str());
        }
        if (name == "Menu")
            return g_variant_new_object_path(menuPath);
        if (name == "ItemIsMenu")
            return g_variant_new_boolean(false);
        if (name == "AttentionIconPixmap" || name == "OverlayIconPixmap")
            return emptyArray(G_VARIANT_TYPE("(iiay)"));
        return g_variant_new_string("");
    }

    void restoreFrom(const char *sender) {
        if (!restore)
            return;
        if (activationToken && g_get_monotonic_time() >= activationToken->expires)
            activationToken.reset();
        std::string token;
        if (activationToken && sender && activationToken->sender == sender) {
            token = std::move(activationToken->value);
            activationToken.reset();
        }
        restore(std::move(token));
    }

    static void itemMethod(GDBusConnection *, const gchar *sender, const gchar *, const gchar *,
                           const gchar *method, GVariant *parameters, GDBusMethodInvocation *call,
                           gpointer data) {
        auto &state = *static_cast<State *>(data);
        const std::string_view name(method);
        if (name == "ProvideXdgActivationToken" && sender) {
            const char *token;
            g_variant_get(parameters, "(&s)", &token);
            state.activationToken =
                ActivationToken{sender, token, g_get_monotonic_time() + activationTokenLifetime};
        } else if (name == "Activate") {
            state.restoreFrom(sender);
        }
        g_dbus_method_invocation_return_value(call, nullptr);
    }

    static GVariant *menuInterfaceProperty(GDBusConnection *, const gchar *, const gchar *,
                                           const gchar *, const gchar *property, GError **,
                                           gpointer) {
        const std::string_view name(property);
        if (name == "Version")
            return g_variant_new_uint32(4);
        if (name == "TextDirection")
            return g_variant_new_string("ltr");
        if (name == "Status")
            return g_variant_new_string("normal");
        return emptyArray(G_VARIANT_TYPE_STRING);
    }

    void jumpToNextMention(const char *sender) {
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
            return;
        lastMentionBuffer = target->buffer->id;
        lastMentionMessage = target->message->id;
        model.actions.push_back({"source-jump", lastMentionBuffer, lastMentionMessage, {}});
        restoreFrom(sender);
    }

    void updateBadge(Badge nextBadge) {
        const auto previous = std::exchange(badge, nextBadge);
        const bool light = lightTrayGlyph();
        if (light != lightGlyph) {
            lightGlyph = light;
            pixmaps = loadPixmaps(light);
        } else if (previous == nextBadge) {
            return;
        }
        g_dbus_connection_emit_signal(bus, nullptr, itemPath, itemInterface, "NewIcon", nullptr,
                                      nullptr);
        const bool hasMention = nextBadge == MentionBadge;
        if (hasMention == (previous == MentionBadge))
            return;
        GVariantBuilder props;
        g_variant_builder_init(&props, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&props, "{sv}", "enabled", g_variant_new_boolean(hasMention));
        auto *item = g_variant_new("(ia{sv})", mentionId, &props);
        g_dbus_connection_emit_signal(
            bus, nullptr, menuPath, menuInterface, "ItemsPropertiesUpdated",
            g_variant_new("(@a(ia{sv})@a(ias))",
                          g_variant_new_array(G_VARIANT_TYPE("(ia{sv})"), &item, 1),
                          emptyArray(G_VARIANT_TYPE("(ias)"))),
            nullptr);
    }

    void menuEvent(gint32 id, std::string_view name, const char *sender) {
        if (name != "clicked")
            return;
        if (id == openId)
            restoreFrom(sender);
        else if (id == mentionId)
            jumpToNextMention(sender);
        else if (id == quitId && quit)
            quit();
    }

    static void menuMethod(GDBusConnection *, const gchar *sender, const gchar *, const gchar *,
                           const gchar *method, GVariant *parameters, GDBusMethodInvocation *call,
                           gpointer data) {
        auto &state = *static_cast<State *>(data);
        const bool hasMention = state.badge == MentionBadge;
        const std::string_view name(method);
        if (name == "GetLayout") {
            gint32 id, depth;
            GVariant *requested;
            g_variant_get(parameters, "(ii@as)", &id, &depth, &requested);
            Variant names(requested);
            if (!validItem(id) || depth < -1)
                return invalidMenuArgument(call);
            g_dbus_method_invocation_return_value(
                call, g_variant_new("(u@(ia{sv}av))", 1u,
                                    menuLayout(id, depth, names.get(), hasMention)));
        } else if (name == "GetGroupProperties") {
            Variant ids(g_variant_get_child_value(parameters, 0));
            Variant names(g_variant_get_child_value(parameters, 1));
            GVariantBuilder properties;
            g_variant_builder_init(&properties, G_VARIANT_TYPE("a(ia{sv})"));
            const auto add = [&](gint32 id) {
                g_variant_builder_add(&properties, "(i@a{sv})", id,
                                      menuProperties(id, names.get(), hasMention));
            };
            GVariantIter items;
            g_variant_iter_init(&items, ids.get());
            if (!g_variant_iter_n_children(&items)) {
                for (gint32 id : {0, openId, mentionId, quitId})
                    add(id);
            } else {
                gint32 id;
                while (g_variant_iter_next(&items, "i", &id)) {
                    if (validItem(id))
                        add(id);
                }
            }
            g_dbus_method_invocation_return_value(call, g_variant_new("(a(ia{sv}))", &properties));
        } else if (name == "GetProperty") {
            gint32 id;
            const char *property;
            g_variant_get(parameters, "(i&s)", &id, &property);
            auto *value = validItem(id) ? menuProperty(id, property, hasMention) : nullptr;
            if (!value)
                return invalidMenuArgument(call);
            g_dbus_method_invocation_return_value(call, g_variant_new("(v)", value));
        } else if (name == "Event") {
            gint32 id;
            const char *event;
            g_variant_get_child(parameters, 0, "i", &id);
            g_variant_get_child(parameters, 1, "&s", &event);
            if (!validItem(id))
                return invalidMenuArgument(call);
            state.menuEvent(id, event, sender);
            g_dbus_method_invocation_return_value(call, nullptr);
        } else if (name == "AboutToShow") {
            gint32 id;
            g_variant_get(parameters, "(i)", &id);
            if (!validItem(id))
                return invalidMenuArgument(call);
            g_dbus_method_invocation_return_value(call, g_variant_new("(b)", false));
        } else {
            Variant entries(g_variant_get_child_value(parameters, 0));
            GVariantBuilder errors;
            g_variant_builder_init(&errors, G_VARIANT_TYPE("ai"));
            GVariantIter items;
            g_variant_iter_init(&items, entries.get());
            if (name == "EventGroup") {
                while (Variant entry{g_variant_iter_next_value(&items)}) {
                    gint32 id;
                    const char *event;
                    g_variant_get_child(entry.get(), 0, "i", &id);
                    g_variant_get_child(entry.get(), 1, "&s", &event);
                    if (validItem(id))
                        state.menuEvent(id, event, sender);
                    else
                        g_variant_builder_add(&errors, "i", id);
                }
                g_dbus_method_invocation_return_value(call, g_variant_new("(ai)", &errors));
            } else {
                gint32 id;
                while (g_variant_iter_next(&items, "i", &id)) {
                    if (!validItem(id))
                        g_variant_builder_add(&errors, "i", id);
                }
                g_dbus_method_invocation_return_value(
                    call, g_variant_new("(@aiai)", emptyArray(G_VARIANT_TYPE_INT32), &errors));
            }
        }
    }
};

Tray::Tray(Model &model, std::function<void(std::string)> restore, std::function<void()> quit)
    : state_(std::make_unique<State>(model, std::move(restore), std::move(quit))) {}

Tray::~Tray() = default;

void Tray::update() {
    const auto &model = state_->model;
    if (!state_->itemObject || model.now < state_->nextUpdate)
        return;
    state_->nextUpdate = model.now + .2;
    Badge badge = NoBadge;
    auto &next = state_->nextDescription;
    auto &mentions = state_->mentionDescription;
    next.clear();
    mentions.clear();
    for (const auto &[id, buffer] : model.buffers) {
        const bool channel = buffer.kind == "channel";
        const int unread = visibleUnreadCount(model.settings, buffer);
        if (channel || buffer.kind == "query") {
            int count = 0;
            forEachTrayMention(model, buffer, [&](const Message &) { ++count; });
            if (count) {
                badge = MentionBadge;
                appendCount(mentions, model, buffer, count);
                mentions += count == 1 ? " mention" : " mentions";
            } else if (unread && badge == NoBadge) {
                badge = UnreadBadge;
            }
        }
        if (channel && unread)
            appendCount(next, model, buffer, unread);
    }
    state_->updateBadge(badge);
    if (!mentions.empty()) {
        if (!next.empty())
            mentions.append("\n").append(next);
        next.swap(mentions);
    }
    if (next.empty())
        next = noUnread;
    if (next == state_->description)
        return;
    if (!g_utf8_validate(next.data(), next.size(), nullptr)) {
        auto *valid = g_utf8_make_valid(next.data(), next.size());
        next = valid;
        g_free(valid);
        if (next == state_->description)
            return;
    }
    auto *escaped = g_markup_escape_text(next.data(), next.size());
    state_->escapedDescription = escaped;
    g_free(escaped);
    state_->description.swap(next);
    g_dbus_connection_emit_signal(state_->bus, nullptr, itemPath, itemInterface, "NewToolTip",
                                  nullptr, nullptr);
}

bool Tray::available() const {
    const auto &watcher = state_->watcher;
    return watcher && watcher->registered && watcher->host &&
           !g_dbus_connection_is_closed(state_->bus);
}
} // namespace blast
