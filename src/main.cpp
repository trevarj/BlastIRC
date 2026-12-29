#include "desktop_core.hpp"
#include "fx/effects.hpp"
#include "model.hpp"
#include "platform/activity.hpp"
#include "platform/capture.hpp"
#include "platform/clipboard.hpp"
#include "platform/desktop_services.hpp"
#include "platform/tray.hpp"
#include "platform/window.hpp"
#include "theme/theme.hpp"
#include "ui/presentation.hpp"
#include "ui/ui.hpp"

#include <core/application_identity.h>
#include <core/deferred_call.h>
#include <core/files/resource_paths.h>
#include <core/input/key_modifiers.h>
#include <core/input/key_symbols.h>
#include <core/timer_manager.h>
#include <core/ui_phase.h>
#include <core/ui_strings.h>
#include <render/animation/animation_manager.h>
#include <render/codecs/codecs.h>
#include <render/gl_shared_context.h>
#include <render/render_context.h>
#include <render/render_target.h>
#include <render/scene/input_dispatcher.h>
#include <render/scene/node.h>
#include <render/text/font_registry.h>
#include <ui/controls/flex.h>
#include <ui/controls/input.h>
#include <ui/controls/label.h>
#include <ui/controls/select_dropdown_popup.h>
#include <wayland-client.h>
#include <wayland/text_input_service.h>
#include <wayland/wayland_connection.h>
#include <wayland/wayland_seat.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <gio/gio.h>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <poll.h>
#include <stdexcept>
#include <sys/prctl.h>
#include <unistd.h>
#include <utility>

namespace {
using Clock = std::chrono::steady_clock;
volatile std::sig_atomic_t stopping = 0;
void stop(int) { stopping = 1; }

class Notifications {
  public:
    struct Destination {
        std::string buffer, message, token;
    };

    ~Notifications() {
        g_cancellable_cancel(cancel_);
        g_object_unref(cancel_);
        if (bus_) {
            g_dbus_connection_signal_unsubscribe(bus_, signals_);
            g_dbus_connection_signal_unsubscribe(bus_, ownerChanged_);
            g_object_unref(bus_);
        }
    }

    void clear() { pending_.clear(); }
    std::optional<Destination> takeActivation() { return std::exchange(activation_, {}); }

    void update(const blast::Model &model, bool focused, Clock::time_point now) {
        if (focused) {
            clear();
            return;
        }
        if (!std::getenv("DBUS_SESSION_BUS_ADDRESS"))
            return;

        for (auto it = pending_.begin(); it != pending_.end();) {
            const auto buffer = model.buffers.find(it->first);
            if (buffer == model.buffers.end() ||
                blast::effectiveNotificationLevel(model.settings, buffer->second) !=
                    it->second.level) {
                it = pending_.erase(it);
                continue;
            }
            if (it->second.deadline > now) {
                ++it;
                continue;
            }
            if (!stopping && sending_ < 8)
                send(it->first, it->second);
            it = pending_.erase(it);
        }
        for (const auto &event : model.effects) {
            if (event.type != "notify" || event.history || event.own)
                continue;
            const auto buffer = model.buffers.find(event.sourceBuffer);
            if (buffer == model.buffers.end() ||
                !blast::permitsNotification(
                    blast::effectiveNotificationLevel(model.settings, buffer->second),
                    event.highlight, buffer->second.kind == "query"))
                continue;
            auto &burst = pending_[event.sourceBuffer];
            if (burst.count++ == 0) {
                burst.deadline = now + std::chrono::milliseconds(700);
                burst.target = event.target;
                burst.nick = event.nick;
                burst.direct = buffer->second.kind == "query";
                burst.level = blast::effectiveNotificationLevel(model.settings, buffer->second);
            }
            burst.text = event.text;
            burst.message = event.id;
            burst.allHighlights &= event.highlight;
        }
    }

  private:
    static constexpr auto service = "org.freedesktop.Notifications";
    static constexpr auto path = "/org/freedesktop/Notifications";

    struct Burst {
        Clock::time_point deadline;
        std::string target, nick, text, message;
        std::size_t count = 0;
        blast::NotificationLevel level = blast::NotificationLevel::Direct;
        bool direct = false, allHighlights = true;
    };
    struct Delivery {
        Notifications *notifications;
        GCancellable *cancel;
        Destination destination;
    };

    std::map<std::string, Burst> pending_;
    std::map<std::pair<std::string, guint32>, Destination> delivered_;
    std::optional<Destination> activation_;
    GCancellable *cancel_ = g_cancellable_new();
    GDBusConnection *bus_ = nullptr;
    guint signals_ = 0, ownerChanged_ = 0;
    unsigned sending_ = 0;

    bool connectBus() {
        if (bus_)
            return true;
        bus_ = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
        if (!bus_)
            return false;
        signals_ =
            g_dbus_connection_signal_subscribe(bus_, service, service, nullptr, path, nullptr,
                                               G_DBUS_SIGNAL_FLAGS_NONE, signal, this, nullptr);
        ownerChanged_ = g_dbus_connection_signal_subscribe(
            bus_, "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
            "/org/freedesktop/DBus", service, G_DBUS_SIGNAL_FLAGS_NONE, signal, this, nullptr);
        return true;
    }

    static void signal(GDBusConnection *, const gchar *sender, const gchar *, const gchar *,
                       const gchar *member, GVariant *parameters, gpointer data) {
        auto &self = *static_cast<Notifications *>(data);
        const std::string_view name(member);
        if (name == "NameOwnerChanged" &&
            g_variant_is_of_type(parameters, G_VARIANT_TYPE("(sss)"))) {
            const char *serviceName, *oldOwner, *newOwner;
            g_variant_get(parameters, "(&s&s&s)", &serviceName, &oldOwner, &newOwner);
            if (*oldOwner)
                std::erase_if(self.delivered_,
                              [&](const auto &item) { return item.first.first == oldOwner; });
        } else if (name == "NotificationClosed" &&
                   g_variant_is_of_type(parameters, G_VARIANT_TYPE("(uu)"))) {
            guint32 id, reason;
            g_variant_get(parameters, "(uu)", &id, &reason);
            self.delivered_.erase({sender, id});
        } else if ((name == "ActivationToken" || name == "ActionInvoked") &&
                   g_variant_is_of_type(parameters, G_VARIANT_TYPE("(us)"))) {
            guint32 id;
            const char *value;
            g_variant_get(parameters, "(u&s)", &id, &value);
            if (auto notice = self.delivered_.find({sender, id}); notice != self.delivered_.end()) {
                if (name == "ActivationToken")
                    notice->second.token = value;
                else if (std::string_view(value) == "default") {
                    self.activation_ = std::move(notice->second);
                    self.delivered_.erase(notice);
                }
            }
        }
    }

    static void sent(GObject *source, GAsyncResult *result, gpointer data) {
        const std::unique_ptr<Delivery> delivery(static_cast<Delivery *>(data));
        auto *reply = g_dbus_connection_send_message_with_reply_finish(G_DBUS_CONNECTION(source),
                                                                       result, nullptr);
        if (!g_cancellable_is_cancelled(delivery->cancel)) {
            auto &self = *delivery->notifications;
            --self.sending_;
            if (reply &&
                g_dbus_message_get_message_type(reply) == G_DBUS_MESSAGE_TYPE_METHOD_RETURN) {
                const auto *sender = g_dbus_message_get_sender(reply);
                auto *body = g_dbus_message_get_body(reply);
                if (sender && body && g_variant_is_of_type(body, G_VARIANT_TYPE("(u)"))) {
                    guint32 id;
                    g_variant_get(body, "(u)", &id);
                    self.delivered_.insert_or_assign({sender, id},
                                                     std::move(delivery->destination));
                }
            }
        }
        if (reply)
            g_object_unref(reply);
        g_object_unref(delivery->cancel);
    }

    void send(const std::string &buffer, Burst &burst) {
        static constexpr auto appId = "io.github.trevarj.blastirc";
        static const std::string icon = [] {
            if (g_getenv("FLATPAK_ID"))
                return std::string(appId);
            std::error_code error;
            const auto iconPath = std::filesystem::canonical(paths::assetPath("icon.png"), error);
            return !error && std::filesystem::is_regular_file(iconPath, error) ? iconPath.string()
                                                                               : std::string(appId);
        }();
        const std::string title = burst.direct
            ? burst.count == 1 ? "Direct message from " + burst.nick
                               : std::to_string(burst.count) + " direct messages from " + burst.target
            : burst.count == 1 ? burst.nick + " in " + burst.target
                               : std::to_string(burst.count) +
                                     (burst.allHighlights ? " mentions in " : " messages in ") +
                                     burst.target;
        if (!g_utf8_validate(title.c_str(), -1, nullptr) ||
            !g_utf8_validate(burst.text.c_str(), -1, nullptr) || !connectBus())
            return;
        gchar *body = g_markup_escape_text(burst.text.c_str(), -1);
        const char *actions[] = {"default", "Open BlastIRC", nullptr};
        GVariantBuilder hints;
        g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&hints, "{sv}", "category", g_variant_new_string("im.received"));
        g_variant_builder_add(&hints, "{sv}", "desktop-entry", g_variant_new_string(appId));
        auto *message = g_dbus_message_new_method_call(service, path, service, "Notify");
        g_dbus_message_set_body(message,
                                g_variant_new("(susss^asa{sv}i)", "BlastIRC", 0u, icon.c_str(),
                                              title.c_str(), body, actions, &hints, -1));
        g_free(body);
        ++sending_;
        g_dbus_connection_send_message_with_reply(
            bus_, message, G_DBUS_SEND_MESSAGE_FLAGS_NONE, 5000, nullptr, cancel_, sent,
            new Delivery{this,
                         G_CANCELLABLE(g_object_ref(cancel_)),
                         {buffer, std::move(burst.message), {}}});
        g_object_unref(message);
    }
};

struct Options {
    int frames = 0;
    std::uint32_t width = 1440, height = 940;
    std::string screenshot;
    std::optional<std::filesystem::path> profile;
    blast::DesktopActivation activation;
    bool activityPath = false;
    std::string activitySession;
};

struct Restart {
    std::unique_ptr<char, decltype(&g_free)> executable{nullptr, g_free};
    Options options;
    bool requested = false;
};

Options options(int argc, char **argv) {
    Options result;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            std::cout
                << "BlastIRC\nUsage: blastirc [--profile-dir DIRECTORY] [--frames N] "
                   "[--size WIDTHxHEIGHT] [--screenshot FILE.bmp] [IRC-URL …]\n"
                   "--profile-dir keeps configuration, data, and cache under DIRECTORY.\n"
                   "--activity-path prints the private Blast Activity snapshot location.\n"
                   "--activity-action SESSION ACTION addresses an existing activity session.\n"
                   "Native Wayland IRCv3 client. C-x j jumps on the selected network; "
                   "C-x b switches buffers; M-x finds buffers, settings, and commands.\n"
                   "Defaults: C-p/C-n select messages; C-r replies; C-e opens reaction search. "
                   "Arrow keys and End retain native text editing.\n"
                   "--frames closes after N rendered frames; --screenshot captures the last "
                   "rendered native framebuffer on quit (also without --frames).\n";
            std::exit(0);
        } else if (arg == "--profile-dir" && i + 1 < argc) {
            if (result.profile || !*argv[i + 1])
                throw std::runtime_error("--profile-dir requires one directory");
            result.profile = argv[++i];
        } else if (arg == "--activity-path") {
            result.activityPath = true;
        } else if (arg == "--activity-action" && i + 2 < argc) {
            result.activitySession = argv[++i];
            result.activation.activity = argv[++i];
            if (result.activitySession.empty() || result.activation.activity.empty())
                throw std::runtime_error("Activity commands require a session and action");
        } else if (arg == "--frames" && i + 1 < argc) {
            const std::string value = argv[++i];
            const auto [end, error] =
                std::from_chars(value.data(), value.data() + value.size(), result.frames);
            if (error != std::errc{} || end != value.data() + value.size() || result.frames < 1)
                throw std::runtime_error("--frames requires a positive integer");
        } else if (arg == "--size" && i + 1 < argc) {
            const std::string value = argv[++i];
            const auto split = value.find('x');
            if (split == std::string::npos)
                throw std::runtime_error("--size requires WIDTHxHEIGHT");
            const auto [widthEnd, widthError] =
                std::from_chars(value.data(), value.data() + split, result.width);
            const auto [heightEnd, heightError] = std::from_chars(
                value.data() + split + 1, value.data() + value.size(), result.height);
            if (widthError != std::errc{} || heightError != std::errc{} ||
                widthEnd != value.data() + split || heightEnd != value.data() + value.size() ||
                result.width < 720 || result.height < 480 || result.width > 32768 ||
                result.height > 32768)
                throw std::runtime_error("--size must be between 720x480 and 32768x32768");
        } else if (arg == "--screenshot" && i + 1 < argc) {
            result.screenshot = argv[++i];
            if (result.screenshot.empty())
                throw std::runtime_error("--screenshot requires a file path");
        } else if (arg.find("://") != arg.npos) {
            if (!blast::irc::parseLink(arg))
                throw std::runtime_error("Invalid IRC link (expected IRC or IRCS without credentials)");
            if (result.activation.links.size() == 16)
                throw std::runtime_error("Open at most 16 IRC links at once");
            result.activation.links.push_back(arg);
        } else {
            throw std::runtime_error("Unknown or incomplete argument; see --help");
        }
    }
    if ((result.activityPath || !result.activitySession.empty()) &&
        ((result.activityPath && !result.activitySession.empty()) ||
         !result.activation.links.empty() || result.frames || !result.screenshot.empty()))
        throw std::runtime_error("Activity commands cannot include windows or URLs");
    if (const auto *token = std::getenv("XDG_ACTIVATION_TOKEN"))
        result.activation.token = token;
    return result;
}

void registerFonts() {
    for (const char *directory : {BLASTIRC_FONT_DIR, BLASTIRC_EMOJI_DIR}) {
        if (!*directory)
            continue;
        std::error_code error;
        std::filesystem::recursive_directory_iterator files(
            directory, std::filesystem::directory_options::skip_permission_denied, error),
            end;
        while (!error && files != end) {
            const auto &path = files->path();
            const auto extension = path.extension();
            if (extension == ".ttf" || extension == ".otf" || extension == ".ttc")
                text::registerFontFile(path);
            files.increment(error);
        }
    }
    text::registerFontFile(paths::assetPath("face-font/BlastIRCFaces-Regular.otf"));
}

// Disconnect observers before their scene owners unwind, including on compositor/renderer failure.
struct SceneBindings {
    WaylandConnection &connection;
    blast::Window &window;
    InputDispatcher &input;
    SelectDropdownPopup &dropdown;
    Node *&root;
    ~SceneBindings() {
        connection.setPointerEventCallback({});
        connection.setKeyboardEventCallback({});
        connection.setKeyboardModifiersCallback({});
        dropdown.closeSelectDropdown();
        root->setPopupContext(nullptr);
        input.pointerLeave();
        input.setFocus(nullptr);
        input.setTextInputContext(nullptr, nullptr);
        input.setSceneRoot(nullptr);
        window.setSceneRoot(nullptr);
        window.setOverlayNode(nullptr);
        window.setConfigureCallback({});
        window.setPrepareFrameCallback({});
        window.setFrameTickCallback({});
        window.setScaleChangedCallback({});
        window.setClosedCallback({});
        window.setRenderedCallback({});
        Input::setTextClipboard(nullptr);
    }
};

int run(int argc, char **argv, Restart &restart) {
    try {
        auto opts = options(argc, argv);
        blast::ProfileActivation profile(opts.profile);
        if (opts.activityPath) {
            if (profile.activityPath().empty())
                throw std::runtime_error("Blast Activity requires a private XDG_RUNTIME_DIR");
            std::cout << profile.activityPath() << '\n';
            return 0;
        }
        if (!opts.activitySession.empty())
            return profile.sendActivity(opts.activitySession, opts.activation) ? 0 : 1;
        if (profile.forward(opts.activation))
            return 0;
        if (!opts.frames)
            restart.executable.reset(g_find_program_in_path(argv[0]));
        unsetenv("XDG_ACTIVATION_TOKEN");
        std::signal(SIGUSR1, SIG_IGN);
        std::signal(SIGINT, stop);
        std::signal(SIGTERM, stop);
        std::signal(SIGPIPE, SIG_IGN);
        prctl(PR_SET_NAME, "blastirc", 0, 0, 0);
        setApplicationIdentity({.name = "blastirc", .envPrefix = "BLASTIRC"});
        setUiStrings({.keyName = {}, .selectPlaceholder = [] { return std::string("Select"); }});
        blast::configureNativeControlBindings();
        codecs::installImageDecoder();

        // The registered IME service outlives connection teardown.
        TextInputService ime;
        WaylandConnection connection;
        connection.connect();
        if (!connection.compositor() || !connection.hasXdgShell())
            throw std::runtime_error("BlastIRC requires Wayland compositor and xdg-shell");
        connection.setTextInputService(&ime);
        auto &clipboard = connection.extension<blast::Clipboard>();
        GlSharedContext shared;
        shared.initialize(connection.display());
        registerFonts();
        RenderContext render;
        render.initialize(shared);
        std::atomic<bool> coreUpdated = false;
        blast::DesktopCore core([&] {
            if (!coreUpdated.exchange(true))
                DeferredCall::callLater([] {});
        });
        blast::Model model;
        const auto foregroundInput = [&] {
            return std::ranges::any_of(model.actions, [](const auto &action) {
                return action.type == "send" || action.type == "command" ||
                       action.type == "retry-send" || action.type == "delete-send";
            });
        };
        blast::Theme theme;
        std::string fontFamily = blast::themeUiFont().family;
        auto uiFontWeight = blast::themeUiFont().weight;
        render.setTextFontFamily(fontFamily);
        AnimationManager animations;
        blast::Window window(connection, opts.width, opts.height);
        window.setRenderContext(&render);
        window.setAnimationManager(&animations);
        ScaledRenderer minimumMetrics(render, 1.f);
        TextFont minimumUiFont, minimumMessageFont;
        float minimumScale = 0, minimumMessageScale = 0;
        std::uint64_t minimumMetricsGeneration = 0;
        const auto syncMinimumHeight = [&] {
            const auto generation = render.textMetricsGeneration();
            const auto scale = blast::themeScale();
            const auto messageScale = blast::themeMessageScale();
            if (minimumScale == scale && minimumMessageScale == messageScale &&
                minimumUiFont == blast::themeUiFont() &&
                minimumMessageFont == blast::themeMessageFont() &&
                minimumMetricsGeneration == generation)
                return;
            window.setMinimumHeight(blast::minimumWindowHeight(minimumMetrics));
            minimumScale = scale;
            minimumMessageScale = messageScale;
            minimumUiFont = blast::themeUiFont();
            minimumMessageFont = blast::themeMessageFont();
            minimumMetricsGeneration = generation;
        };
        syncMinimumHeight();
        InputDispatcher input;
        SelectDropdownPopup dropdown(connection, render);
        std::optional<blast::Ui> view;
        Flex loading;
        loading.setFill(blast::themeColor("surface"));
        loading.setJustify(FlexJustify::Center);
        auto loadingLabel = std::make_unique<Label>();
        loadingLabel->setText("Loading saved conversations…");
        loading.addChild(std::move(loadingLabel));
        Node *root = &loading;
        window.setSceneRoot(root);
        blast::Effects effects;
        blast::Capture capture(window, !opts.screenshot.empty());
        window.setOverlayNode(&capture);
        SceneBindings bindings{connection, window, input, dropdown, root};
        auto nextTick = Clock::now();
        std::uint64_t frame = 0;
        bool laidOutBeforeEffects = false, animationsAtLayout = false;

        bool closeRequested = false, restoreRequested = false;
        const auto closeWindow = [&] { closeRequested = true; };
        bool windowRendered = false;
        std::optional<std::string> activationToken;
        const auto activateWindow = [&](std::string token) {
            activationToken = std::move(token);
            restoreRequested = true;
            nextTick = Clock::now();
        };
        blast::DesktopActivity activity;
        double nextActivity = 0;
        bool previewsEnabled = false, sharing = false;
        bool quitRequested = false;
        uint64_t readAllRequest = 0;
        const auto admitActivation = [&](blast::DesktopActivation activation) {
            const auto &action = activation.activity;
            if (!action.empty()) {
                if (!view)
                    return;
                if (action == "quit") {
                    quitRequested = true;
                    return;
                }
                if (action == "read-all") {
                    if (readAllRequest == model.readAllResult.requestId) {
                        model.actions.push_back({"read-all", {}, {}, {}, ++readAllRequest});
                        nextTick = Clock::now();
                    }
                    return;
                }
                if (action == "mention") {
                    if (!activity.jumpToNextMention(model))
                        return;
                } else if (action != "open") {
                    const auto id = activity.target(model, action);
                    if (!id.empty())
                        view->execute("buffer:" + id);
                    else if (!activity.jumpToPreview(model, profile.activitySession(), action,
                                                     model.settings.activityPreviews &&
                                                         blast::desktopUnlocked()))
                        return;
                }
            }
            for (auto &link : activation.links)
                if (model.incomingIrcLinks.size() < 32)
                    model.incomingIrcLinks.push_back(std::move(link));
            activateWindow(std::move(activation.token));
        };
        if (!opts.activation.links.empty() || !opts.activation.token.empty())
            admitActivation(std::move(opts.activation));
        blast::ReleaseCheck releaseCheck;
        bool desktopIdle = false;
        Notifications notifications;
        std::optional<blast::Tray> tray;
        bool hiddenForSummary = false;
        const auto canHide = [&] {
            return hiddenForSummary || (tray && tray->available()) || profile.widgetAvailable();
        };
        const auto quitting = [&] {
            return stopping || quitRequested || restart.requested || model.quit;
        };
        window.setClosedCallback(closeWindow);
        window.setRenderedCallback([&] {
            windowRendered = true;
            if (!view)
                return;
            ++frame;
            if (opts.frames && frame >= static_cast<std::uint64_t>(opts.frames))
                quitRequested = true;
            else if (opts.frames)
                window.requestRedraw();
        });
        window.setConfigureCallback([&](std::uint32_t, std::uint32_t) {
            nextTick = Clock::now();
            if (view && (root->width() != static_cast<float>(window.width()) ||
                         root->height() != static_cast<float>(window.height())))
                view->invalidateInputGeometry();
            window.requestLayout();
        });
        window.setScaleChangedCallback([&](float) {
            nextTick = Clock::now();
            if (view)
                view->invalidateInputGeometry();
            window.requestLayout();
        });
        const auto layoutScene = [&] {
            if (!window.isRunning() || currentUiPhase() == UiPhase::Layout ||
                currentUiPhase() == UiPhase::Render)
                return false;
            if (!render.makeCurrent(window.renderTarget()))
                return false;
            UiPhaseScope phase(UiPhase::Layout);
            root->setSize(static_cast<float>(window.width()), static_cast<float>(window.height()));
            root->layout(window.renderTarget().renderer());
            capture.setSize(static_cast<float>(window.width()),
                            static_cast<float>(window.height()));
            input.syncPointerHover();
            // Ancestor scrolling can move the caret after Input's own layout has completed.
            if (auto *area = input.focusedArea())
                if (auto *client = area->textInputClient())
                    ime.notifyClientStateChanged(client, TextInputChangeCause::Other);
            return true;
        };
        const auto requestRestart = [&] {
            const auto *launcher = restart.executable.get();
            if (!launcher || !g_file_test(launcher, G_FILE_TEST_IS_REGULAR) ||
                !g_file_test(launcher, G_FILE_TEST_IS_EXECUTABLE)) {
                model.status = "Cannot restart BlastIRC: launcher is not executable";
                return;
            }
            restart.requested = true;
        };
        blast::WindowActions windowActions{
            .minimize = [&] { window.minimize(); },
            .toggleMaximize = [&] { window.toggleMaximize(); },
            .close = closeWindow,
            .restart = opts.frames ? std::function<void()>{} : requestRestart,
            .beginMove = [&](std::uint32_t serial) { window.beginMove(serial); },
            .beginResize = [&](std::uint32_t serial,
                               std::uint32_t edge) { window.beginResize(serial, edge); },
            .maximized = [&] { return window.maximized(); },
            .keyboardComposeEnabled =
                [&](bool enabled) { return connection.setKeyboardComposeEnabled(enabled); },
            .synchronizeLayout =
                [&] {
                    if (currentUiPhase() == UiPhase::Layout || currentUiPhase() == UiPhase::Render)
                        return false;
                    view->update(static_cast<float>(window.width()),
                                 static_cast<float>(window.height()),
                                 window.effectiveBufferScale());
                    // Input can mutate the scene after this barrier; the frame still needs its
                    // pass.
                    return layoutScene();
                },
            .requestFrame = [&] { window.requestFrameTick(); },
            .makePreviewContextCurrent = [&] { return render.makeCurrent(window.renderTarget()); },
        };
        window.setPrepareFrameCallback([&](bool, bool needsLayout) {
            // Native animation ticks run after the core update and may change geometry again.
            if (needsLayout && (!laidOutBeforeEffects || animationsAtLayout))
                layoutScene();
        });
        window.setFrameTickCallback([&](float) {
            if (view)
                view->applyPendingResize();
            // Finish the frame's changed input geometry before another captured event.
            if (root->layoutDirty())
                layoutScene();
        });
        input.setCursorShapeCallback([&](std::uint32_t serial, std::uint32_t shape) {
            connection.setCursorShape(serial, shape);
        });
        connection.setPointerEventCallback([&](const PointerEvent &event) {
            if (!view || !window.isRunning())
                return;
            auto &ui = *view;
            if (event.touch) {
                if (event.type == PointerEvent::Type::Enter ||
                    (event.type == PointerEvent::Type::Button && event.pressed)) {
                    if (ui.prepareTouchPress())
                        return;
                } else if (event.type == PointerEvent::Type::Leave) {
                    if (ui.consumeTouchLeave())
                        return;
                } else if ((event.type == PointerEvent::Type::Motion ||
                            event.type == PointerEvent::Type::Button) &&
                           ui.retiredTouch()) {
                    if (event.type == PointerEvent::Type::Button)
                        ui.discardPointerRelease(event.button, true);
                    return;
                }
            }
            if (event.type == PointerEvent::Type::Button && event.pressed) {
                clipboard.setInputSerial(event.serial);
                if (!event.touch)
                    ui.prepareMousePress();
            }
            if (dropdown.onPointerEvent(event)) {
                if (event.type == PointerEvent::Type::Button && !event.pressed)
                    ui.discardPointerRelease(event.button, event.touch);
                return;
            }
            const float x = static_cast<float>(event.sx), y = static_cast<float>(event.sy);
            const bool mainSurface = event.surface == window.wlSurface();
            if (mainSurface && (event.type == PointerEvent::Type::Axis ||
                                (event.type == PointerEvent::Type::Button && event.pressed) ||
                                (event.type == PointerEvent::Type::Enter && event.touch)))
                ui.beginPointerInteraction(x, y, event.type != PointerEvent::Type::Axis);
            if (mainSurface && event.type == PointerEvent::Type::Button &&
                ui.handlePointerButton(event.button, event.pressed, x, y, event.touch))
                return;
            if (!mainSurface) {
                if (event.type == PointerEvent::Type::Button && !event.pressed)
                    ui.discardPointerRelease(event.button, event.touch);
                return;
            }
            switch (event.type) {
            case PointerEvent::Type::Enter:
                input.pointerEnter(x, y, event.serial);
                break;
            case PointerEvent::Type::Leave:
                input.pointerLeave();
                break;
            case PointerEvent::Type::Motion:
                ui.handlePointerMotion(x, y, event.touch);
                if (!event.touch || !ui.retiredTouch())
                    input.pointerMotion(x, y, event.serial);
                break;
            case PointerEvent::Type::Button:
                input.pointerButton(x, y, event.button, event.pressed, event.serial, event.time,
                                    event.touch, event.touch ? 0 : connection.keyboardModifiers());
                break;
            case PointerEvent::Type::Axis:
                input.pointerAxis(x, y, event.axis, event.axisSource, event.axisValue,
                                  event.axisDiscrete, event.axisValue120, event.axisLines,
                                  event.axisGestureSerial);
                break;
            }
        });
        std::uint32_t popupOpeningKey = 0;
        connection.setKeyboardEventCallback([&](const KeyboardEvent &event) {
            if (!view || !window.isRunning())
                return;
            auto &ui = *view;
            if (event.pressed && !event.repeat)
                clipboard.setInputSerial(connection.lastInputSerial());
            if (popupOpeningKey && event.key == popupOpeningKey) {
                if (event.pressed && event.repeat)
                    return;
                // Retire Ui's consumed-key state too; a fresh press can follow a release
                // lost while another surface had keyboard focus.
                ui.handleKey({.sym = event.sym,
                              .utf32 = event.utf32,
                              .modifiers = event.modifiers,
                              .pressed = false,
                              .preedit = event.preedit},
                             event.key);
                popupOpeningKey = 0;
                if (!event.pressed)
                    return;
            }
            if (dropdown.isSelectDropdownOpen()) {
                if (event.pressed && !event.preedit && event.modifiers == KeyMod::Ctrl &&
                    event.sym == XKB_KEY_g)
                    model.status.clear();
                auto menuKey = event;
                const int step = blast::emacsListStep(event.sym, event.modifiers);
                if (!event.preedit &&
                    (step || (event.modifiers == KeyMod::Ctrl && event.sym == XKB_KEY_g))) {
                    menuKey.sym = step > 0 ? XKB_KEY_Down : step < 0 ? XKB_KEY_Up : XKB_KEY_Escape;
                    menuKey.utf32 = 0;
                    menuKey.modifiers = 0;
                }
                dropdown.onKeyboardEvent(menuKey);
                return;
            }
            if (connection.lastKeyboardSurface() != window.wlSurface())
                return;
            if (event.pressed && !KeySymbol::isModifier(event.sym) &&
                !ui.synchronizeInput(event.sym))
                throw std::runtime_error("Native keyboard input arrived during layout");
            if (auto *focused = input.focusedArea(); focused && focused->capturesAllKeys()) {
                // Key recorders must receive Tab too, before the dispatcher's focus-navigation
                // defaults.
                focused->dispatchKey(event.sym, event.utf32, event.modifiers, event.pressed,
                                     event.preedit);
                return;
            }
            const InputArea::KeyData key{.sym = event.sym,
                                         .utf32 = event.utf32,
                                         .modifiers = event.modifiers,
                                         .pressed = event.pressed,
                                         .preedit = event.preedit};
            if (!ui.handleKey(key, event.key, event.repeat))
                input.keyEvent(event.sym, event.utf32, event.modifiers, event.pressed,
                               event.preedit);
            if (event.pressed && !event.preedit && KeySymbol::isEnterOrSpace(event.sym) &&
                dropdown.isSelectDropdownOpen())
                popupOpeningKey = event.key;
        });

        const auto syncBackgroundBlur = [&] {
            if (!view)
                return;
            model.backgroundBlurSupported = window.supportsBackgroundBlur();
            window.setBackgroundBlur(model.backgroundBlurSupported &&
                                     model.settings.backgroundBlur &&
                                     blast::themeSurfaceAlpha() < 1.f);
        };
        const auto showWindow = [&] {
            windowRendered = false;
            if (!window.initialize())
                throw std::runtime_error("Cannot create BlastIRC native Wayland window");
            syncBackgroundBlur();
            dropdown.setParent(window.xdgSurface(), window.wlSurface(),
                               connection.outputForSurface(window.wlSurface()));
            input.setTextInputContext(window.wlSurface(), &ime);
            if (view)
                view->invalidateInputGeometry();
            window.requestUpdate();
        };
        const auto hideWindow = [&] {
            dropdown.closeSelectDropdown();
            dropdown.setParent(static_cast<xdg_surface *>(nullptr), nullptr, nullptr);
            input.pointerLeave();
            input.setTextInputContext(nullptr, nullptr);
            popupOpeningKey = 0;
            activationToken.reset();
            windowRendered = false;
            window.hide();
        };
        showWindow();
        const auto startView = [&](bool active) {
            theme.update(model);
            view.emplace(model, clipboard);
            view->setInputDispatcher(input);
            view->setWindowActions(std::move(windowActions));
            view->setWindowActive(active);
            root = &view->root();
            root->setAnimationManager(&animations);
            root->setPopupContext(&dropdown);
            window.setSceneRoot(root);
            input.setSceneRoot(root);
            Input::setTextClipboard(&clipboard);
            effects.attach(*root);
            window.requestUpdate();
        };
        const auto persist = [&] {
            if (!view)
                return core.finish(model);
            view->flush();
            core.finish(model, [&] { view->flush(); });
        };
        std::vector<pollfd> fds;
        fds.reserve(8);
        try {
            while (!quitting()) {
                laidOutBeforeEffects = false;
                for (auto &callback : DeferredCall::takePending())
                    callback();
                for (int i = 0; i < 16 && g_main_context_iteration(nullptr, false); ++i) {
                }
                if (quitting())
                    break;
                for (auto &activation : profile.receive())
                    admitActivation(std::move(activation));
                if (auto destination = notifications.takeActivation()) {
                    model.actions.push_back({"source-jump",
                                             std::move(destination->buffer),
                                             std::move(destination->message),
                                             {}});
                    activateWindow(std::move(destination->token));
                }
                if (!window.isRunning() && (restoreRequested || !canHide())) {
                    hiddenForSummary = false;
                    showWindow();
                }
                restoreRequested = false;
                if (windowRendered && activationToken) {
                    window.activate(*activationToken);
                    activationToken.reset();
                }
                while (wl_display_prepare_read(connection.display()) != 0) {
                    if (wl_display_dispatch_pending(connection.display()) < 0)
                        throw std::runtime_error(connection.describeDisplayError(errno));
                }
                bool needsWrite = false;
                int flushed;
                do {
                    flushed = wl_display_flush(connection.display());
                } while (flushed < 0 && errno == EINTR && !stopping);
                if (flushed < 0) {
                    if (errno == EAGAIN)
                        needsWrite = true;
                    else {
                        const int error = errno;
                        wl_display_cancel_read(connection.display());
                        if (stopping)
                            break;
                        throw std::runtime_error(connection.describeDisplayError(error));
                    }
                }
                fds.clear();
                fds.push_back({wl_display_get_fd(connection.display()),
                               static_cast<short>(POLLIN | (needsWrite ? POLLOUT : 0)), 0});
                const int wakeFd = DeferredCall::wakeFd();
                if (wakeFd >= 0)
                    fds.push_back({wakeFd, POLLIN, 0});
                clipboard.appendPollFds(fds);
                const auto remaining =
                    std::chrono::ceil<std::chrono::milliseconds>(nextTick - Clock::now()).count();
                int timeout = static_cast<int>(std::max<std::int64_t>(0, remaining));
                for (const int deadline :
                     {connection.repeatPollTimeoutMs(), TimerManager::instance().pollTimeoutMs()})
                    if (deadline >= 0)
                        timeout = std::min(timeout, deadline);
                if (coreUpdated.load() || foregroundInput() || Surface::hasPendingFrameWork() ||
                    Surface::hasPendingRenders())
                    timeout = 0;
                const int polled = poll(fds.data(), fds.size(), timeout);
                if (polled < 0) {
                    const int error = errno;
                    wl_display_cancel_read(connection.display());
                    if (error == EINTR)
                        continue;
                    throw std::runtime_error("Native event poll failed: " +
                                             std::string(std::strerror(error)));
                }
                if (fds.front().revents & POLLIN) {
                    if (wl_display_read_events(connection.display()) < 0)
                        throw std::runtime_error(connection.describeDisplayError(errno));
                } else {
                    wl_display_cancel_read(connection.display());
                }
                if (wl_display_dispatch_pending(connection.display()) < 0)
                    throw std::runtime_error(connection.describeDisplayError(errno));
                if (fds.front().revents & (POLLERR | POLLHUP | POLLNVAL))
                    throw std::runtime_error(connection.describeDisplayError());
                if (wakeFd >= 0 && fds[1].revents & POLLIN)
                    DeferredCall::drainWakeFd();
                if (std::exchange(closeRequested, false)) {
                    hiddenForSummary = view && view->chatSummaryRunning();
                    if (canHide())
                        hideWindow();
                    else
                        break;
                }
                const bool active = window.isRunning() &&
                                    connection.lastKeyboardSurface() == window.wlSurface() &&
                                    window.activated() && !window.suspended();
                if (view)
                    view->setWindowActive(active);
                clipboard.dispatchPoll(fds);
                connection.repeatTick();
                TimerManager::instance().tick();
                const auto now = Clock::now();
                const bool tickDue = now >= nextTick;
                if (tickDue)
                    nextTick = now + std::chrono::milliseconds(16);
                const bool foreground = foregroundInput();
                const bool updateDue = coreUpdated.exchange(false) || foreground || tickDue;
                if (updateDue) {
                    model.now = core.now();
                    bool ready = false;
                    if (!quitting()) {
                        UiPhaseScope phase(UiPhase::Update);
                        ready = core.exchange(model, active && windowRendered, foreground);
                    }
                    if (ready && !view)
                        startView(active);
                }
                if (updateDue && view && !quitting()) {
                    UiPhaseScope phase(UiPhase::Update);
                    const auto idle = window.desktopIdle(model.settings.idleAwayMinutes * 60'000u);
                    if (const bool next = idle.value_or(false); next != desktopIdle) {
                        desktopIdle = next;
                        model.actions.push_back({"desktop-idle", {}, next ? "idle" : "active", {}});
                    }
                    if (auto release = releaseCheck.update(model.settings.checkReleases);
                        !release.empty())
                        model.newerRelease = std::move(release);
                    if (!model.settings.checkReleases)
                        model.newerRelease.clear();
                    if (!model.settings.showTrayIcon)
                        tray.reset();
                    else if (!tray && !opts.frames)
                        tray.emplace(model, activity, activateWindow,
                                     [&] { quitRequested = true; });
                    if (tray)
                        tray->update();
                    if (!opts.frames && model.now >= nextActivity) {
                        const bool connected = profile.refreshActivity();
                        nextActivity = model.now + (connected ? .2 : .8);
                        if (connected) {
                            const bool unlocked =
                                model.settings.activityPreviews && blast::desktopUnlocked();
                            if (model.desktopActivityChanged || sharing != unlocked ||
                                previewsEnabled != model.settings.activityPreviews ||
                                profile.needsActivity()) {
                                previewsEnabled = model.settings.activityPreviews;
                                sharing = unlocked;
                                model.desktopActivityChanged = false;
                                profile.publishActivity(
                                    activity.snapshot(model, profile.activitySession(), unlocked));
                            } else {
                                profile.publishActivity();
                            }
                        }
                    }
                    notifications.update(model, active, now);
                    const auto revision = blast::themeRevision();
                    theme.update(model);
                    syncBackgroundBlur();
                    if (revision != blast::themeRevision())
                        root->markPaintDirty();
                    if (fontFamily != blast::themeUiFont().family) {
                        fontFamily = blast::themeUiFont().family;
                        render.setTextFontFamily(fontFamily);
                        root->markLayoutDirty();
                    }
                    if (uiFontWeight != blast::themeUiFont().weight) {
                        uiFontWeight = blast::themeUiFont().weight;
                        root->markLayoutDirty();
                    }
                    syncMinimumHeight();
                    view->update(static_cast<float>(window.width()),
                                 static_cast<float>(window.height()),
                                 window.effectiveBufferScale());
                    if (window.isRunning() && root->layoutDirty()) {
                        laidOutBeforeEffects = layoutScene();
                        animationsAtLayout = animations.hasActive();
                    }
                    effects.draw(model);
                    model.effects.clear();
                }
                if (!quitting()) {
                    // The SDK suppresses node callbacks during Update/Layout; schedule their
                    // accumulated work now.
                    if (root->layoutDirty())
                        window.requestLayout();
                    else if (root->paintDirty())
                        window.requestRedraw();
                    Surface::drainPendingFrameWork();
                    Surface::drainPendingRenders();
                }
            }
        } catch (...) {
            try {
                persist();
            } catch (const std::exception &error) {
                std::cerr << "BlastIRC: saving during shutdown failed: " << error.what() << '\n';
            }
            throw;
        }
        persist();
        if (!opts.screenshot.empty() && frame) {
            capture.save(opts.screenshot);
            std::cout << "Screenshot: " << opts.screenshot << '\n';
        }
        std::cout << "BlastIRC closed after " << frame << " frames\n";
        if (restart.requested)
            restart.options = std::move(opts);
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "BlastIRC: " << error.what() << '\n';
        return 1;
    }
}
} // namespace

int main(int argc, char **argv) {
    Restart restart;
    const int status = run(argc, argv, restart);
    if (status || !restart.requested || stopping)
        return status;

    auto &opts = restart.options;
    auto size = std::to_string(opts.width) + 'x' + std::to_string(opts.height);
    char sizeOption[] = "--size", profileOption[] = "--profile-dir",
         screenshotOption[] = "--screenshot";
    char *arguments[8]{argv[0], sizeOption, size.data()};
    auto next = arguments + 3;
    if (opts.profile) {
        *next++ = profileOption;
        *next++ = const_cast<char *>(opts.profile->c_str());
    }
    if (!opts.screenshot.empty()) {
        *next++ = screenshotOption;
        *next = opts.screenshot.data();
    }

    std::cout.flush();
    execv(restart.executable.get(), arguments);
    const int error = errno;
    std::cerr << "BlastIRC: restarting failed: " << std::strerror(error) << '\n';
    return 1;
}
