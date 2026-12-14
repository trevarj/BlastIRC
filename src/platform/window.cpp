#include "platform/window.hpp"

#include <algorithm>
#include <gio/gio.h>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>
#include <string_view>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <wayland-client.h>
#include <wayland/wayland_connection.h>
#include <wlr-foreign-toplevel-management-unstable-v1-client-protocol.h>
#include <xdg-activation-v1-client-protocol.h>
#include <xdg-shell-client-protocol.h>
#ifdef BLASTIRC_HAVE_BACKGROUND_EFFECT
#include <ext-background-effect-v1-client-protocol.h>
#endif
#ifdef BLASTIRC_HAVE_IDLE_NOTIFY
#include <ext-idle-notify-v1-client-protocol.h>
#endif

namespace blast {
namespace {

#ifdef BLASTIRC_HAVE_IDLE_NOTIFY
class DesktopIdle final : public WaylandExtension {
  public:
    explicit DesktopIdle(WaylandConnection &connection) : connection_(connection) {}

    void onGlobal(wl_registry *registry, std::uint32_t name, std::string_view interface,
                  std::uint32_t) override {
        if (interface == ext_idle_notifier_v1_interface.name && !manager_) {
            manager_ = static_cast<ext_idle_notifier_v1 *>(
                wl_registry_bind(registry, name, &ext_idle_notifier_v1_interface, 1));
            managerName_ = name;
        } else if (interface == wl_seat_interface.name) {
            reset();
            seatName_ = name;
        }
    }

    void onGlobalRemove(std::uint32_t name) override {
        if (name == managerName_)
            releaseGlobals();
        if (name == seatName_) {
            reset();
            seatName_ = 0;
        }
    }

    void releaseGlobals() override {
        reset();
        if (manager_)
            ext_idle_notifier_v1_destroy(std::exchange(manager_, nullptr));
        managerName_ = 0;
    }

    std::optional<bool> update(std::uint32_t timeout) {
        if (timeout != timeout_)
            reset();
        if (!manager_ || !seatName_ || !connection_.seat())
            return std::nullopt;
        if (timeout && !notification_) {
            timeout_ = timeout;
            notification_ =
                ext_idle_notifier_v1_get_idle_notification(manager_, timeout, connection_.seat());
            static constexpr ext_idle_notification_v1_listener listener{
                .idled = [](void *self, ext_idle_notification_v1 *) {
                    static_cast<DesktopIdle *>(self)->idle_ = true;
                },
                .resumed = [](void *self, ext_idle_notification_v1 *) {
                    static_cast<DesktopIdle *>(self)->idle_ = false;
                },
            };
            ext_idle_notification_v1_add_listener(notification_, &listener, this);
        }
        return idle_;
    }

  private:
    void reset() {
        if (notification_)
            ext_idle_notification_v1_destroy(std::exchange(notification_, nullptr));
        timeout_ = 0;
        idle_ = false;
    }

    WaylandConnection &connection_;
    ext_idle_notifier_v1 *manager_ = nullptr;
    ext_idle_notification_v1 *notification_ = nullptr;
    std::uint32_t managerName_ = 0, seatName_ = 0, timeout_ = 0;
    bool idle_ = false;
};
#endif
constexpr std::string_view appId = "io.github.trevarj.blastirc";

std::string umbrielSocket() {
    const auto *socketPath = g_getenv("UMBRIEL_SOCKET");
    std::string path;
    if (socketPath && *socketPath) {
        path = socketPath;
    } else {
        const auto *wayland = g_getenv("WAYLAND_DISPLAY");
        if (!wayland || std::string_view(wayland).contains('/'))
            return {};
        path = std::string(g_get_user_runtime_dir()) + "/umbriel-" + wayland + ".sock";
    }
    return g_file_test(path.c_str(), G_FILE_TEST_EXISTS) ? path : std::string{};
}

void focusUmbrielWindow(const std::string &path) {
    const auto deadline = g_get_monotonic_time() + 40'000;
    const auto request = [&](const nlohmann::json &message) {
        std::unique_ptr<GSocket, decltype(&g_object_unref)> socket(
            g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT,
                         nullptr),
            g_object_unref);
        if (!socket)
            return nlohmann::json{};
        g_socket_set_blocking(socket.get(), false);
        std::unique_ptr<GSocketAddress, decltype(&g_object_unref)> address(
            g_unix_socket_address_new(path.c_str()), g_object_unref);
        if (!g_socket_connect(socket.get(), address.get(), nullptr, nullptr))
            return nlohmann::json{};
        std::unique_ptr<GCredentials, decltype(&g_object_unref)> peer(
            g_socket_get_credentials(socket.get(), nullptr), g_object_unref);
        if (!peer || g_credentials_get_unix_user(peer.get(), nullptr) != getuid())
            return nlohmann::json{};
        const auto wire = message.dump() + '\n';
        if (g_socket_send(socket.get(), wire.data(), wire.size(), nullptr, nullptr) !=
            static_cast<gssize>(wire.size()))
            return nlohmann::json{};
        std::string reply;
        char chunk[4096];
        while (reply.size() < 1024 * 1024) {
            const auto remaining = deadline - g_get_monotonic_time();
            if (remaining <= 0 ||
                !g_socket_condition_timed_wait(socket.get(), G_IO_IN, remaining, nullptr, nullptr))
                break;
            const auto size =
                g_socket_receive(socket.get(), chunk, sizeof(chunk), nullptr, nullptr);
            if (size <= 0)
                break;
            reply.append(chunk, size);
            if (const auto end = reply.find('\n', reply.size() - size); end != reply.npos) {
                reply.resize(end);
                return nlohmann::json::parse(reply, nullptr, false);
            }
        }
        return nlohmann::json{};
    };
    const auto windows = request({{"cmd", "windows"}});
    if (!windows.contains("ok") || !windows["ok"].is_array())
        return;
    std::string id;
    for (const auto &window : windows["ok"]) {
        if (!window.is_object() || !window.contains("pid") || window["pid"] != getpid() ||
            !window.contains("app_id") || window["app_id"] != appId || !window.contains("parent") ||
            window["parent"] != "" || !window.contains("id") || !window["id"].is_string())
            continue;
        if (!id.empty() || window["id"] == "")
            return;
        id = window["id"].get<std::string>();
    }
    if (!id.empty())
        request({{"cmd", "action"}, {"action", "window-focus"}, {"window", id}});
}

class WindowActivation final : public WaylandExtension {
  public:
    explicit WindowActivation(WaylandConnection &connection) : connection_(connection) {}

    void activate(wl_surface *surface, const std::string &token) {
        cancelFocus();
        if (!token.empty()) {
            if (activation_)
                xdg_activation_v1_activate(activation_, token.c_str(), surface);
            return;
        }

        const auto socket = umbrielSocket();
        // Include announcements for the first buffer commit before identifying this window.
        if ((!manager_ && socket.empty()) || wl_display_roundtrip(connection_.display()) < 0)
            return;
        if (!socket.empty()) {
            focusUmbrielWindow(socket);
        } else if (manager_) {
            focusPending_ = true;
            focusUniqueToplevel();
        }
    }

    void cancelFocus() { focusPending_ = false; }

    void onGlobal(wl_registry *registry, std::uint32_t name, std::string_view interface,
                  std::uint32_t) override {
        if (!activation_ && interface == xdg_activation_v1_interface.name) {
            activationName_ = name;
            activation_ = static_cast<xdg_activation_v1 *>(
                wl_registry_bind(registry, name, &xdg_activation_v1_interface, 1));
        } else if (!manager_ && interface == zwlr_foreign_toplevel_manager_v1_interface.name) {
            static const zwlr_foreign_toplevel_manager_v1_listener listener = {
                .toplevel =
                    [](void *data, zwlr_foreign_toplevel_manager_v1 *,
                       zwlr_foreign_toplevel_handle_v1 *handle) {
                        static_cast<WindowActivation *>(data)->track(handle);
                    },
                .finished =
                    [](void *data, zwlr_foreign_toplevel_manager_v1 *) {
                        static_cast<WindowActivation *>(data)->releaseToplevels();
                    },
            };
            managerName_ = name;
            manager_ = static_cast<zwlr_foreign_toplevel_manager_v1 *>(
                wl_registry_bind(registry, name, &zwlr_foreign_toplevel_manager_v1_interface, 1));
            zwlr_foreign_toplevel_manager_v1_add_listener(manager_, &listener, this);
        }
    }

    void onGlobalRemove(std::uint32_t name) override {
        if (activation_ && name == activationName_)
            xdg_activation_v1_destroy(std::exchange(activation_, nullptr));
        if (manager_ && name == managerName_) {
            zwlr_foreign_toplevel_manager_v1_stop(manager_);
            releaseToplevels();
        }
    }

    void releaseGlobals() override {
        onGlobalRemove(activationName_);
        onGlobalRemove(managerName_);
    }

  private:
    struct Toplevel {
        bool ready = false;
        bool matches = false;
    };

    void focusUniqueToplevel() {
        if (!focusPending_)
            return;
        zwlr_foreign_toplevel_handle_v1 *match = nullptr;
        bool ambiguous = false;
        for (const auto &[handle, state] : toplevels_) {
            if (!state.ready)
                return;
            if (state.matches) {
                ambiguous |= match != nullptr;
                match = handle;
            }
        }
        cancelFocus();
        if (match && !ambiguous) {
            if (auto *seat = connection_.seat())
                zwlr_foreign_toplevel_handle_v1_activate(match, seat);
        }
    }

    void track(zwlr_foreign_toplevel_handle_v1 *handle) {
        static const zwlr_foreign_toplevel_handle_v1_listener listener = {
            .title = [](void *, zwlr_foreign_toplevel_handle_v1 *, const char *) {},
            .app_id =
                [](void *data, zwlr_foreign_toplevel_handle_v1 *handle, const char *id) {
                    auto &state = static_cast<WindowActivation *>(data)->toplevels_.at(handle);
                    state.matches = id == appId;
                    state.ready = false;
                },
            .output_enter = [](void *, zwlr_foreign_toplevel_handle_v1 *, wl_output *) {},
            .output_leave = [](void *, zwlr_foreign_toplevel_handle_v1 *, wl_output *) {},
            .state = [](void *, zwlr_foreign_toplevel_handle_v1 *, wl_array *) {},
            .done =
                [](void *data, zwlr_foreign_toplevel_handle_v1 *handle) {
                    auto &self = *static_cast<WindowActivation *>(data);
                    self.toplevels_.at(handle).ready = true;
                    self.focusUniqueToplevel();
                },
            .closed =
                [](void *data, zwlr_foreign_toplevel_handle_v1 *handle) {
                    auto &self = *static_cast<WindowActivation *>(data);
                    self.toplevels_.erase(handle);
                    zwlr_foreign_toplevel_handle_v1_destroy(handle);
                    self.focusUniqueToplevel();
                },
            .parent = nullptr,
        };
        toplevels_.try_emplace(handle);
        zwlr_foreign_toplevel_handle_v1_add_listener(handle, &listener, this);
    }

    void releaseToplevels() {
        cancelFocus();
        for (const auto &[handle, state] : toplevels_)
            zwlr_foreign_toplevel_handle_v1_destroy(handle);
        toplevels_.clear();
        zwlr_foreign_toplevel_manager_v1_destroy(std::exchange(manager_, nullptr));
    }

    WaylandConnection &connection_;
    xdg_activation_v1 *activation_ = nullptr;
    zwlr_foreign_toplevel_manager_v1 *manager_ = nullptr;
    std::uint32_t activationName_ = 0, managerName_ = 0;
    bool focusPending_ = false;
    std::unordered_map<zwlr_foreign_toplevel_handle_v1 *, Toplevel> toplevels_;
};

#ifdef BLASTIRC_HAVE_BACKGROUND_EFFECT
class BackgroundEffectGlobals final : public WaylandExtension {
  public:
    explicit BackgroundEffectGlobals(WaylandConnection &) {}

    ext_background_effect_manager_v1 *blurManager() const { return blurSupported_ ? manager_ : nullptr; }

    void onGlobal(wl_registry *registry, std::uint32_t name, std::string_view interface,
                  std::uint32_t) override {
        if (manager_ || interface != ext_background_effect_manager_v1_interface.name)
            return;
        static const ext_background_effect_manager_v1_listener listener = {
            .capabilities =
                [](void *data, ext_background_effect_manager_v1 *, std::uint32_t flags) {
                    // The corrected wire flag is 1; wayland-protocols 1.45 generated zero.
                    static_cast<BackgroundEffectGlobals *>(data)->blurSupported_ = (flags & 1u) != 0;
                },
        };
        managerName_ = name;
        manager_ = static_cast<ext_background_effect_manager_v1 *>(
            wl_registry_bind(registry, name, &ext_background_effect_manager_v1_interface, 1));
        ext_background_effect_manager_v1_add_listener(manager_, &listener, this);
    }

    void onGlobalRemove(std::uint32_t name) override {
        if (name == managerName_)
            releaseGlobals();
    }

    void releaseGlobals() override {
        if (manager_)
            ext_background_effect_manager_v1_destroy(std::exchange(manager_, nullptr));
        blurSupported_ = false;
    }

  private:
    ext_background_effect_manager_v1 *manager_ = nullptr;
    std::uint32_t managerName_ = 0;
    bool blurSupported_ = false;
};
#endif
} // namespace

Window::Window(WaylandConnection &connection, std::uint32_t width, std::uint32_t height)
    : Surface(connection), width_(width), height_(std::max(height, 480u)), normalWidth_(width),
      normalHeight_(height_) {
    setDebugName("BlastIRC");
    connection.extension<WindowActivation>();
#ifdef BLASTIRC_HAVE_BACKGROUND_EFFECT
    connection.extension<BackgroundEffectGlobals>();
#endif
}

Window::~Window() { hide(); }

void Window::hide() {
    if (m_surface)
        m_connection.extension<WindowActivation>().cancelFocus();
    m_connection.unregisterSurface(m_surface);
#ifdef BLASTIRC_HAVE_BACKGROUND_EFFECT
    clearBackgroundBlur();
#endif
    destroyRole();
    destroySurface();
}

void Window::activate(const std::string &token) {
    if (m_surface)
        m_connection.extension<WindowActivation>().activate(m_surface, token);
}

std::optional<bool> Window::desktopIdle([[maybe_unused]] std::uint32_t timeoutMs) {
#ifdef BLASTIRC_HAVE_IDLE_NOTIFY
    return m_connection.extension<DesktopIdle>().update(timeoutMs);
#else
    return std::nullopt;
#endif
}

bool Window::initialize() {
    if (!m_connection.hasXdgShell() || !createWlSurface())
        return false;
    setBufferScale(1);
    xdgSurface_ = xdg_wm_base_get_xdg_surface(m_connection.xdgWmBase(), m_surface);
    if (!xdgSurface_)
        return false;
    static const xdg_surface_listener surfaceListener = {.configure = configure};
    xdg_surface_add_listener(xdgSurface_, &surfaceListener, this);
    toplevel_ = xdg_surface_get_toplevel(xdgSurface_);
    if (!toplevel_)
        return false;
    static const xdg_toplevel_listener listener = {
        .configure = configureToplevel,
        .close = closeToplevel,
        .configure_bounds = configureBounds,
        .wm_capabilities = capabilities,
    };
    xdg_toplevel_add_listener(toplevel_, &listener, this);
    xdg_toplevel_set_title(toplevel_, "BlastIRC");
    xdg_toplevel_set_app_id(toplevel_, appId.data());
    xdg_toplevel_set_min_size(toplevel_, 720, static_cast<std::int32_t>(minimumHeight_));
    if (maximized_)
        xdg_toplevel_set_maximized(toplevel_);
    wl_surface_commit(m_surface);
    wl_display_flush(m_connection.display());
    if (wl_display_roundtrip(m_connection.display()) < 0)
        return false;
    setRunning(true);
    return true;
}

void Window::setMinimumHeight(std::uint32_t height) {
    height = std::clamp(height, 480u,
                        static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()));
    if (!toplevel_) {
        height_ = std::max(height_, height);
        normalHeight_ = std::max(normalHeight_, height);
    }
    if (minimumHeight_ == height)
        return;
    minimumHeight_ = height;
    if (toplevel_) {
        xdg_toplevel_set_min_size(toplevel_, 720, static_cast<std::int32_t>(minimumHeight_));
        wl_surface_commit(m_surface);
        wl_display_flush(m_connection.display());
    }
}

bool Window::supportsBackgroundBlur() const {
#ifdef BLASTIRC_HAVE_BACKGROUND_EFFECT
    return m_connection.extension<BackgroundEffectGlobals>().blurManager() != nullptr;
#else
    return false;
#endif
}

void Window::setBackgroundBlur(bool enabled) {
    if (std::exchange(backgroundBlur_, enabled) != enabled)
        requestRedraw();
}

#ifdef BLASTIRC_HAVE_BACKGROUND_EFFECT
void Window::updateBackgroundBlur() {
    if (!backgroundBlur_) {
        clearBackgroundBlur();
        return;
    }
    const auto size = std::pair(width(), height());
    if (blurSize_ == size)
        return;
    if (!backgroundEffect_) {
        auto *manager = m_connection.extension<BackgroundEffectGlobals>().blurManager();
        if (!manager)
            return;
        backgroundEffect_ = ext_background_effect_manager_v1_get_background_effect(manager, m_surface);
        if (!backgroundEffect_)
            return;
    }
    auto *region = wl_compositor_create_region(m_connection.compositor());
    if (!region)
        return;
    wl_region_add(region, 0, 0, width(), height());
    ext_background_effect_surface_v1_set_blur_region(backgroundEffect_, region);
    wl_region_destroy(region);
    blurSize_ = size;
}

void Window::clearBackgroundBlur() {
    if (backgroundEffect_)
        ext_background_effect_surface_v1_destroy(std::exchange(backgroundEffect_, nullptr));
    blurSize_ = {};
}
#endif

void Window::minimize() {
    if (toplevel_)
        xdg_toplevel_set_minimized(toplevel_);
}

void Window::toggleMaximize() {
    if (!toplevel_)
        return;
    if (maximized_)
        xdg_toplevel_unset_maximized(toplevel_);
    else
        xdg_toplevel_set_maximized(toplevel_);
}

void Window::beginMove(std::uint32_t serial) {
    if (toplevel_ && m_connection.seat() && serial)
        xdg_toplevel_move(toplevel_, m_connection.seat(), serial);
}

void Window::beginResize(std::uint32_t serial, std::uint32_t edge) {
    switch (edge) {
    case XDG_TOPLEVEL_RESIZE_EDGE_TOP:
    case XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM:
    case XDG_TOPLEVEL_RESIZE_EDGE_LEFT:
    case XDG_TOPLEVEL_RESIZE_EDGE_RIGHT:
    case XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT:
    case XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT:
    case XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT:
    case XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT:
        if (toplevel_ && m_connection.seat() && serial)
            xdg_toplevel_resize(toplevel_, m_connection.seat(), serial, edge);
        break;
    default:
        break;
    }
}

void Window::configure(void *data, xdg_surface *surface, std::uint32_t serial) {
    auto &self = *static_cast<Window *>(data);
    xdg_surface_ack_configure(surface, serial);
    self.maximized_ = self.pendingMaximized_;
    self.fullscreen_ = self.pendingFullscreen_;
    self.activated_ = self.pendingActivated_;
    self.resizing_ = self.pendingResizing_;
    self.suspended_ = self.pendingSuspended_;
    xdg_surface_set_window_geometry(surface, 0, 0, self.width_, self.height_);
    self.Surface::onConfigure(self.width_, self.height_);
}

void Window::configureToplevel(void *data, xdg_toplevel *, std::int32_t width, std::int32_t height,
                               wl_array *states) {
    auto &self = *static_cast<Window *>(data);
    self.pendingMaximized_ = self.pendingFullscreen_ = self.pendingActivated_ =
        self.pendingResizing_ = false;
    self.pendingSuspended_ = false;
    const auto *values = static_cast<const std::uint32_t *>(states->data);
    for (std::size_t i = 0; i < states->size / sizeof(*values); ++i) {
        self.pendingMaximized_ |= values[i] == XDG_TOPLEVEL_STATE_MAXIMIZED;
        self.pendingFullscreen_ |= values[i] == XDG_TOPLEVEL_STATE_FULLSCREEN;
        self.pendingActivated_ |= values[i] == XDG_TOPLEVEL_STATE_ACTIVATED;
        self.pendingResizing_ |= values[i] == XDG_TOPLEVEL_STATE_RESIZING;
        self.pendingSuspended_ |= values[i] == XDG_TOPLEVEL_STATE_SUSPENDED;
    }
    const bool normal = !self.pendingMaximized_ && !self.pendingFullscreen_;
    if (width > 0)
        self.width_ = static_cast<std::uint32_t>(width);
    else if (normal)
        self.width_ = self.normalWidth_;
    if (height > 0)
        self.height_ = static_cast<std::uint32_t>(height);
    else if (normal)
        self.height_ = std::max(self.normalHeight_, self.minimumHeight_);
    // Use the sole output's reported logical bounds before mapping, when the
    // compositor leaves sizing to us. Fit even if the zoom minimum is larger.
    if (normal && self.width() == 0 && (width == 0 || height == 0)) {
        const auto &outputs = self.m_connection.outputs();
        if (outputs.size() == 1) {
            const auto &output = outputs.front();
            if (width == 0 && output.logicalWidth > 0)
                self.width_ =
                    std::min(self.width_, static_cast<std::uint32_t>(output.logicalWidth));
            if (height == 0 && output.logicalHeight > 0)
                self.height_ =
                    std::min(self.height_, static_cast<std::uint32_t>(output.logicalHeight));
        }
    }
    if (normal) {
        self.normalWidth_ = self.width_;
        self.normalHeight_ = self.height_;
    }
}

void Window::closeToplevel(void *data, xdg_toplevel *) {
    auto &self = *static_cast<Window *>(data);
    if (self.closed_)
        self.closed_();
}

void Window::configureBounds(void *, xdg_toplevel *, std::int32_t, std::int32_t) {}
void Window::capabilities(void *, xdg_toplevel *, wl_array *) {}

void Window::render() {
    if (!renderContext() || !renderTarget().isReady())
        return;
#ifdef BLASTIRC_HAVE_BACKGROUND_EFFECT
    // The following EGL swap commits the blur and matching buffer together.
    updateBackgroundBlur();
#endif
    Surface::render();
    if (rendered_)
        rendered_();
}

void Window::destroyRole() {
    if (toplevel_)
        xdg_toplevel_destroy(toplevel_);
    if (xdgSurface_)
        xdg_surface_destroy(xdgSurface_);
    toplevel_ = nullptr;
    xdgSurface_ = nullptr;
}
} // namespace blast
