#include "desktop_services.hpp"
#include "irc/protocol.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <curl/curl.h>
#include <fcntl.h>
#include <glib.h>
#include <nlohmann/json.hpp>
#include <pwd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace blast {
namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;
constexpr auto feed = "https://api.github.com/repos/trevarj/BlastIRC/releases/latest";
constexpr std::size_t linkCountLimit = 16, activationTokenLimit = 1024;
constexpr auto packetLimit = activationTokenLimit + 1 + linkCountLimit * (irc::ircLinkLimit + 1);
constexpr std::string_view activityProtocol = "blast-activity/1 ";
constexpr std::size_t activityLimit = 60 * 1024;

std::optional<std::array<unsigned, 3>> version(std::string_view text) {
    if (text.starts_with('v'))
        text.remove_prefix(1);
    std::array<unsigned, 3> parts{};
    for (auto &part : parts) {
        if (text.empty())
            return std::nullopt;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), part);
        if (error != std::errc{})
            return std::nullopt;
        text.remove_prefix(end - text.data());
        if (&part == &parts.back())
            return text.empty() ? std::optional{parts} : std::nullopt;
        if (!text.starts_with('.'))
            return std::nullopt;
        text.remove_prefix(1);
    }
    return std::nullopt;
}

std::string checkRelease(std::stop_token stop) {
    static const bool curlReady = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    if (!curlReady || stop.stop_requested())
        return {};
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl)
        return {};
    std::string response;
    curl_easy_setopt(curl.get(), CURLOPT_URL, feed);
    curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, "BlastIRC/" BLASTIRC_VERSION);
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, 2500L);
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, 5000L);
    curl_easy_setopt(curl.get(), CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, &stop);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION,
                     +[](void *data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                         return static_cast<std::stop_token *>(data)->stop_requested();
                     });
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION,
                     +[](char *bytes, std::size_t size, std::size_t count, void *data) {
                         auto &body = *static_cast<std::string *>(data);
                         const auto length = size * count;
                         if (length > 256 * 1024 - body.size())
                             return std::size_t{0};
                         body.append(bytes, length);
                         return length;
                     });
    long status = 0;
    if (!stop.stop_requested() && curl_easy_perform(curl.get()) == CURLE_OK &&
        curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status) == CURLE_OK && status == 200)
        return newerRelease(BLASTIRC_VERSION, response);
    return {};
}

[[noreturn]] void systemError(const char *operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

fs::path location(const char *variable, const char *fallback) {
    if (const char *base = std::getenv(variable); base && *base == '/')
        return fs::weakly_canonical(fs::path(base) / "blastirc");
    const char *home = std::getenv("HOME");
    if (!home || *home != '/') {
        const auto *account = getpwuid(geteuid());
        home = account ? account->pw_dir : nullptr;
        if (!home || *home != '/')
            throw std::runtime_error("Cannot determine the profile directory");
    }
    return fs::weakly_canonical(fs::path(home) / fallback / "blastirc");
}

struct Fd {
    int value;
    explicit Fd(int descriptor) : value(descriptor) {}
    Fd(Fd &&other) noexcept : value(std::exchange(other.value, -1)) {}
    Fd &operator=(Fd &&other) noexcept {
        std::swap(value, other.value);
        return *this;
    }
    ~Fd() {
        if (value >= 0)
            close(value);
    }
};

Fd activationSocket() {
    Fd fd(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (fd.value < 0)
        systemError("Creating the profile activation socket");
    return fd;
}

bool sameUser(int fd) {
    ucred credentials{};
    socklen_t length = sizeof(credentials);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &length) == 0 &&
           credentials.uid == geteuid();
}

bool validActivationToken(std::string_view value) {
    return value.size() <= activationTokenLimit && std::ranges::all_of(value, [](unsigned char c) {
               return c >= 32 && c < 127;
           });
}

bool validAction(const std::string &action) {
    return action == "open" || action == "mention" || action == "quit" || action == "read-all" ||
           (action.size() == 36 && g_uuid_string_is_valid(action.c_str()));
}

std::string runtimePath(const std::string &name) {
    const auto *root = g_getenv("XDG_RUNTIME_DIR");
    const auto owned = [](const char *path) {
        struct stat info{};
        return lstat(path, &info) == 0 && S_ISDIR(info.st_mode) && info.st_uid == geteuid() &&
               (info.st_mode & 0777) == 0700;
    };
    if (!root || *root != '/' || !owned(root))
        return {};
    const auto dir = fs::path(root) / "blastirc";
    if ((mkdir(dir.c_str(), 0700) && errno != EEXIST) || !owned(dir.c_str()))
        return {};
    return (dir / (name + ".json")).string();
}

struct ActivityLease {
    std::string session;
    gint64 expires;
};

std::optional<ActivityLease> readLease(const std::string &path) {
    Fd file(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    struct stat info{};
    if (file.value < 0 || fstat(file.value, &info) || !S_ISREG(info.st_mode) ||
        info.st_uid != geteuid() || (info.st_mode & 0777) != 0600)
        return {};
    const auto now = g_get_real_time();
    const auto stamp = info.st_mtim.tv_sec * G_TIME_SPAN_SECOND + info.st_mtim.tv_nsec / 1000;
    const auto expires = stamp + 7 * G_TIME_SPAN_SECOND;
    if (stamp > now || now >= expires)
        return {};
    std::array<char, activityProtocol.size() + 37> text{};
    const auto length = read(file.value, text.data(), text.size());
    if (length != ssize_t(activityProtocol.size()) &&
        length != ssize_t(activityProtocol.size() + 36))
        return {};
    std::string_view value(text.data(), length);
    if (!value.starts_with(activityProtocol))
        return {};
    value.remove_prefix(activityProtocol.size());
    if (!value.empty() && !g_uuid_string_is_valid(value.data()))
        return {};
    return ActivityLease{std::string(value), expires};
}

std::optional<DesktopActivation> decode(std::string_view packet) {
    const auto separator = packet.find('\0');
    if (separator == packet.npos || !validActivationToken(packet.substr(0, separator)))
        return std::nullopt;
    DesktopActivation activation{std::string(packet.substr(0, separator)), {}};
    packet.remove_prefix(separator + 1);
    while (!packet.empty()) {
        const auto end = packet.find('\0');
        const auto url = packet.substr(0, end);
        if (end == packet.npos || activation.links.size() == linkCountLimit || !irc::parseLink(url))
            return std::nullopt;
        activation.links.emplace_back(url);
        packet.remove_prefix(end + 1);
    }
    return activation;
}
} // namespace

std::string newerRelease(std::string_view build, std::string_view response) {
    const auto document = nlohmann::json::parse(response, nullptr, false);
    if (!document.is_object())
        return {};
    for (auto key : {"draft", "prerelease"}) {
        const auto field = document.find(key);
        if (field == document.end() || !field->is_boolean() || field->get<bool>())
            return {};
    }
    const auto tag = document.find("tag_name");
    if (tag == document.end() || !tag->is_string())
        return {};
    const auto &name = tag->get_ref<const std::string &>();
    const auto current = version(build), candidate = version(name);
    return current && candidate && *candidate > *current ? name : std::string{};
}

std::string ReleaseCheck::update(bool enabled) {
    if (result_.valid()) {
        if (!enabled)
            worker_.request_stop();
        if (result_.wait_for(0s) != std::future_status::ready)
            return {};
        auto release = result_.get();
        if (worker_.get_stop_token().stop_requested())
            checked_ = false;
        else if (enabled)
            return release;
    }
    if (enabled && !checked_) {
        std::promise<std::string> result;
        result_ = result.get_future();
        worker_ = std::jthread([result = std::move(result)](std::stop_token stop) mutable {
            result.set_value(checkRelease(stop));
        });
        checked_ = true;
    }
    return {};
}

struct ProfileActivation::Impl {
    using Clock = std::chrono::steady_clock;
    sockaddr_un address{};
    socklen_t length = 0;
    Fd listener = activationSocket();
    std::vector<std::pair<Fd, Clock::time_point>> peers;
    std::string path, lease, session, previous;
    Clock::time_point sent{};
    gint64 readyUntil = 0;
    bool owner = false;

    void retire() {
        if (owner && !path.empty())
            unlink(path.c_str());
        previous.clear();
        session.clear();
        readyUntil = 0;
    }

    ~Impl() { retire(); }

    Fd connectProfile() const {
        auto peer = activationSocket();
        if (connect(peer.value, reinterpret_cast<const sockaddr *>(&address), length) != 0)
            return Fd(-1);
        if (!sameUser(peer.value))
            throw std::runtime_error("Profile activation endpoint is owned by a different user");
        return peer;
    }

    explicit Impl(const std::optional<fs::path> &profile) {
        if (profile) {
            const auto root = fs::weakly_canonical(fs::absolute(*profile));
            for (const auto &[var, name] : {std::pair{"XDG_CONFIG_HOME", "config"},
                                            {"XDG_DATA_HOME", "data"}, {"XDG_CACHE_HOME", "cache"}})
                if (setenv(var, (root / name).c_str(), 1) != 0)
                    systemError("Setting the portable profile location");
        }
        const auto key = location("XDG_CONFIG_HOME", ".config").native() + '\0' +
                         location("XDG_DATA_HOME", ".local/share").native();
        std::unique_ptr<char, decltype(&g_free)> hash(
            g_compute_checksum_for_data(G_CHECKSUM_SHA256,
                                        reinterpret_cast<const guchar *>(key.data()), key.size()),
            g_free);
        const auto name = "blastirc-" + std::to_string(geteuid()) + "-" + hash.get();
        path = runtimePath(name);
        if (!path.empty())
            lease = path + ".widget";
        address.sun_family = AF_UNIX;
        std::memcpy(address.sun_path + 1, name.data(), name.size());
        length = offsetof(sockaddr_un, sun_path) + 1 + name.size();
    }

    bool claim() {
        if (bind(listener.value, reinterpret_cast<sockaddr *>(&address), length) != 0) {
            if (errno == EADDRINUSE)
                return false;
            systemError("Binding the profile activation socket");
        }
        if (listen(listener.value, 16) != 0)
            systemError("Listening for profile activations");
        owner = true;
        retire();
        return true;
    }
};

ProfileActivation::ProfileActivation(const std::optional<fs::path> &profile)
    : impl_(std::make_unique<Impl>(profile)) {}
ProfileActivation::~ProfileActivation() = default;

bool ProfileActivation::forward(const DesktopActivation &activation) {
    auto &state = *impl_;
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (state.claim())
            return false;
        auto peer = state.connectProfile();
        if (peer.value >= 0) {
            if (activation.links.size() > linkCountLimit)
                throw std::runtime_error("Open at most 16 IRC links at once");
            std::string packet = validActivationToken(activation.token) ? activation.token : "";
            packet += '\0';
            for (const auto &url : activation.links) {
                packet += url;
                packet += '\0';
            }
            if (send(peer.value, packet.data(), packet.size(), MSG_NOSIGNAL) ==
                static_cast<ssize_t>(packet.size()))
                return true;
            systemError("Forwarding IRC links to the active profile");
        }
        if (errno != ECONNREFUSED && errno != EAGAIN && errno != EINTR)
            systemError("Contacting the active profile");
        std::this_thread::sleep_for(10ms);
    }
    throw std::runtime_error("The active profile cannot accept an activation");
}

std::vector<DesktopActivation> ProfileActivation::receive() {
    auto &state = *impl_;
    std::vector<DesktopActivation> result;
    const auto now = Impl::Clock::now();
    for (int i = 0; i < 16 && state.peers.size() < 16; ++i) {
        Fd peer(accept4(state.listener.value, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
        if (peer.value < 0)
            break;
        if (sameUser(peer.value))
            state.peers.emplace_back(std::move(peer), now);
    }
    std::erase_if(state.peers, [&](auto &entry) {
        std::array<char, packetLimit> buffer;
        const auto length = recv(entry.first.value, buffer.data(), buffer.size(), MSG_TRUNC);
        if (length < 0 && (errno == EAGAIN || errno == EINTR))
            return now - entry.second >= 1s;
        if (length <= 0 || static_cast<std::size_t>(length) > buffer.size())
            return true;
        std::string_view packet(buffer.data(), static_cast<std::size_t>(length));
        if (packet.starts_with(activityProtocol)) {
            packet.remove_prefix(activityProtocol.size());
            if ((!widgetAvailable() && !refreshActivity()) ||
                !packet.starts_with(state.session + " "))
                return true;
            packet.remove_prefix(state.session.size() + 1);
            const auto separator = packet.find('\0');
            if (separator == packet.npos || !validActivationToken(packet.substr(separator + 1)))
                return true;
            std::string action(packet.substr(0, separator));
            if (validAction(action))
                result.push_back(
                    {std::string(packet.substr(separator + 1)), {}, std::move(action)});
        } else if (auto activation = decode(packet))
            result.push_back(std::move(*activation));
        return true;
    });
    return result;
}

const std::string &ProfileActivation::activityPath() const { return impl_->path; }

bool ProfileActivation::refreshActivity() {
    auto &state = *impl_;
    if (!state.owner || state.path.empty())
        return false;
    const auto lease = readLease(state.lease);
    if (!lease) {
        if (!state.session.empty() && !widgetAvailable())
            state.retire();
        return false;
    }
    if (state.session.empty()) {
        auto *id = g_uuid_string_random();
        state.session = id;
        g_free(id);
    }
    if (lease->session == state.session) {
        if (!state.readyUntil)
            state.previous.clear();
        state.readyUntil = lease->expires;
        return true;
    }
    if (widgetAvailable())
        return true;
    state.readyUntil = 0;
    const nlohmann::json hello{{"v", 1},        {"session", state.session},
                               {"total", 0},    {"unread", 0},
                               {"mentions", 0}, {"chats", nlohmann::json::array()}};
    publishActivity(hello.dump());
    return false;
}

bool ProfileActivation::widgetAvailable() const { return impl_->readyUntil > g_get_real_time(); }

const std::string &ProfileActivation::activitySession() const { return impl_->session; }

bool ProfileActivation::needsActivity() const { return impl_->previous.empty(); }

void ProfileActivation::publishActivity(std::string snapshot) {
    auto &state = *impl_;
    const auto now = Impl::Clock::now();
    if (!state.owner || state.session.empty())
        return;
    if (!snapshot.empty() && state.previous != snapshot) {
        if (snapshot.size() > activityLimit ||
            !g_file_set_contents_full(state.path.c_str(), snapshot.data(), snapshot.size(),
                                      G_FILE_SET_CONTENTS_CONSISTENT, 0600, nullptr))
            return state.retire();
        state.previous = std::move(snapshot);
    } else {
        if (now - state.sent < 2s)
            return;
        if (utimensat(AT_FDCWD, state.path.c_str(), nullptr, AT_SYMLINK_NOFOLLOW) != 0)
            return state.retire();
    }
    state.sent = now;
}

bool ProfileActivation::sendActivity(const std::string &session,
                                     const DesktopActivation &activation) {
    if (!g_uuid_string_is_valid(session.c_str()) || !validAction(activation.activity))
        return false;
    auto peer = impl_->connectProfile();
    if (peer.value < 0)
        return false;
    std::string packet = std::string(activityProtocol) + session + " " + activation.activity;
    packet += '\0';
    if (validActivationToken(activation.token))
        packet += activation.token;
    return send(peer.value, packet.data(), packet.size(), MSG_NOSIGNAL) ==
           static_cast<ssize_t>(packet.size());
}

} // namespace blast
