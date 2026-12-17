#include "irc/protocol.hpp"
#include "model.hpp"
#include "platform/activity.hpp"
#include "platform/desktop_services.hpp"
#include <arpa/inet.h>
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;
using blast::irc::parseLink;

void linkChecks() {
    const auto link = parseLink("IRCS://irc.Example:7000/%23one,#two");
    assert(link && link->tls && link->port == 7000 && link->host == "irc.example" &&
           link->channels == (std::vector<std::string>{"#one", "#two"}));
    const auto ipv6 = parseLink("irc://[::1]/room");
    assert(ipv6 && !ipv6->tls && ipv6->port == 6667 && ipv6->host == "::1" &&
           ipv6->channels == std::vector<std::string>{"#room"});
    for (auto malformed : {"irc://user:pass@irc.example/#room", "irc://user%40irc.example/",
                           "ircs://host/#room?pass=hidden", "ircs://host/#room,needkey",
                           "ircs://host/#room%00", "ircs://host/#room%0D%0AQUIT",
                           "ircs://host/#room%20password", "ircs://host/#room%7f",
                           "ircs://host/#room%ff", "ircs://host/#room%C2%85",
                           "irc://host:/", "irc://[::1]x/", "irc://host:65536/"})
        assert(!parseLink(malformed));
}

void profileChecks() {
    char path[] = "/tmp/blastirc-profile-check-XXXXXX";
    assert(mkdtemp(path));
    const fs::path directory(path), root = directory / "one", other = directory / "two";
    assert(setenv("XDG_RUNTIME_DIR", path, 1) == 0);
    fs::create_directory(root);
    fs::create_directory_symlink(root, directory / "alias");
    blast::ProfileActivation primary(root);
    assert(!primary.forward({}));
    blast::ProfileActivation secondary(directory / "alias");
    blast::ProfileActivation independent(other);
    assert(!independent.forward({}));
    assert(fs::path(std::getenv("XDG_CONFIG_HOME")) == other / "config");
    assert(fs::path(std::getenv("XDG_DATA_HOME")) == other / "data");
    assert(fs::path(std::getenv("XDG_CACHE_HOME")) == other / "cache");
    assert(!fs::exists(root / "config") && !fs::exists(other));
    const blast::DesktopActivation request{"fixture-token", {"ircs://host/#room", "irc://other/"}};
    assert(secondary.forward(request));
    assert(independent.receive().empty());
    const auto delivered = primary.receive();
    assert(delivered.size() == 1 && delivered.front().token == request.token &&
           delivered.front().links == request.links);
    const auto &snapshot = primary.activityPath();
    assert(snapshot == secondary.activityPath() && snapshot != independent.activityPath());
    const auto lease = snapshot + ".widget";
    assert(!primary.refreshActivity() && !primary.widgetAvailable());
    std::ofstream(lease) << "blast-activity/1 ";
    assert(chmod(lease.c_str(), 0600) == 0);
    assert(!primary.refreshActivity() && !primary.widgetAvailable());
    const auto session =
        nlohmann::json::parse(std::ifstream(snapshot)).at("session").get<std::string>();
    assert((fs::status(snapshot).permissions() & fs::perms::all) ==
           (fs::perms::owner_read | fs::perms::owner_write));
    std::ofstream(lease) << "blast-activity/1 " << session << "extra";
    assert(!primary.refreshActivity());
    std::ofstream(lease) << "blast-activity/1 " << session;
    fs::last_write_time(lease, fs::file_time_type::clock::now() - std::chrono::minutes(1));
    assert(!primary.refreshActivity() && !primary.widgetAvailable());
    std::ofstream(lease) << "blast-activity/1 ";
    assert(!primary.refreshActivity());
    const auto current = primary.activitySession();
    assert(!current.empty() && current != session);
    std::ofstream(lease) << "blast-activity/1 " << current;
    assert(primary.refreshActivity() && primary.widgetAvailable());
    assert(!secondary.sendActivity(current, {"", {}, "irc://host/#join"}));
    assert(secondary.sendActivity(session, {"", {}, "quit"}));
    assert(primary.receive().empty());
    assert(secondary.sendActivity(session, {"", {}, "read-all"}));
    assert(primary.receive().empty());
    assert(secondary.sendActivity(current, {"", {}, "read-all"}));
    const auto readAll = primary.receive();
    assert(readAll.size() == 1 && readAll.front().activity == "read-all" &&
           readAll.front().token.empty() && readAll.front().links.empty());
    assert(secondary.sendActivity(current, {"wayland", {}, "mention"}));
    const auto activated = primary.receive();
    assert(activated.size() == 1 && activated.front().activity == "mention" &&
           activated.front().token == "wayland" && activated.front().links.empty());
    assert(independent.receive().empty());
    primary.publishActivity(std::string(64 * 1024, 'x'));
    assert(!primary.widgetAvailable() && !fs::exists(snapshot));
    assert(secondary.sendActivity(current, {"", {}, "read-all"}));
    assert(primary.receive().empty());
    blast::ProfileActivation unowned(directory / "stopped");
    assert(!unowned.sendActivity(current, {"", {}, "read-all"}));
    fs::remove_all(directory);
}

void activityChecks() {
    using namespace blast;
    Model model;
    DesktopActivity activity;
    const auto chat = [&](std::string target, bool direct = false) -> Buffer & {
        const auto id = "work/" + target;
        auto &b = model.buffers[id];
        b.id = id;
        b.server = "work";
        b.target = target;
        b.kind = direct ? "query" : "channel";
        return b;
    };
    const auto append = [](Buffer &b, std::string text) -> Message & {
        auto &m = b.messages.emplace_back();
        m.nick = "Mara";
        m.text = text;
        m.id = std::to_string(++b.unread);
        m.timestamp = b.unread;
        m.previewOrigin = PreviewOrigin::Chat;
        return m;
    };
    auto &room = chat("#room");
    room.readMarker = append(room, "already read").id;
    append(room, "one").time = "2024-01-02T00:00:00Z";
    auto &two = append(room, "two");
    two.mention = true;
    two.orderingTimestamp = two.timestamp;
    two.timestamp = 0;
    two.time = "2024-01-01T01:30:00+01:30";
    append(room, "deleted").deleted = true;
    append(room, "backfill").previewOrigin = PreviewOrigin::Excluded;
    append(room, "notice").previewOrigin = PreviewOrigin::Excluded;
    append(room, "self").own = true;
    append(room, "ignored").nick = "fool";
    model.settings.foolRules.push_back({"fool"});
    auto &dm = chat("Mara", true);
    append(dm, "private text");
    model.activeBuffer = dm.id;
    auto &muted = chat("#muted");
    append(muted, "quiet").mention = true;
    muted.muted = true;
    auto &archived = chat("#archived");
    append(archived, "archived");
    archived.archived = true;
    const auto snapshot = [&](bool unlocked) {
        const auto raw = activity.snapshot(model, "test", unlocked);
        assert(raw.find("private text") == std::string::npos);
        const auto data = nlohmann::json::parse(raw);
        assert(data["previewAvailability"] == (!model.settings.activityPreviews ? "disabled"
                                               : unlocked                       ? "available"
                                                                                : "unavailable"));
        return data;
    };
    const auto disabled = snapshot(true);
    assert(disabled["chats"][0]["lines"].empty() && !disabled["chats"][0].contains("lineTimes") &&
           !disabled["chats"][0].contains("lineTargets"));
    assert(disabled["readAll"]["chats"] == 4 && disabled["readAll"]["requestId"] == 0);
    model.settings.activityPreviews = true;
    const auto locked = snapshot(false)["chats"][0];
    assert(locked["lines"].empty() && !locked.contains("lineTimes") &&
           !locked.contains("lineTargets"));
    const auto data = snapshot(true);
    assert(data["total"] == 2 && data["mentions"] == 2);
    const auto &rows = data["chats"];
    assert(rows[0]["title"] == "#room" && rows[1]["title"] == "Mara");
    assert(rows[0]["lines"] == nlohmann::json::array({"Mara: one", "Mara: two"}));
    assert(rows[0]["lineTimes"] == nlohmann::json::array({2, 1704067200}));
    assert(rows[1]["lines"].empty() && !rows[1].contains("lineTimes") &&
           !rows[1].contains("lineTargets"));
    const auto oneTarget = rows[0]["lineTargets"][0].get<std::string>();
    const auto twoTarget = rows[0]["lineTargets"][1].get<std::string>();
    const auto id = rows[0]["id"].get<std::string>();
    assert(activity.target(model, id) == room.id);
    auto &three = append(room, "three");
    three.orderingTimestamp = three.timestamp;
    three.timestamp = 0;
    three.time = "invalid";
    append(room, "four");
    const auto next = snapshot(true);
    assert(next["chats"][0]["id"] == id);
    assert(next["chats"][0]["lines"] ==
           nlohmann::json::array({"Mara: two", "Mara: three", "Mara: four"}));
    assert(next["chats"][0]["lineTimes"] == nlohmann::json::array({1704067200, 0, 10}));
    const auto &targets = next["chats"][0]["lineTargets"];
    const auto middle = targets[1].get<std::string>();
    assert(targets.size() == 3 && targets[0] == twoTarget && targets[2] != middle);
    assert(!activity.jumpToPreview(model, "test", oneTarget, true));
    assert(!activity.jumpToPreview(model, "other session", middle, true));
    assert(!activity.jumpToPreview(model, "test", middle, false));
    assert(!activity.jumpToPreview(model, "test", id, true));
    model.settings.activityPreviews = false;
    assert(!activity.jumpToPreview(model, "test", middle, true));
    model.settings.activityPreviews = true;
    room.archived = true;
    assert(!activity.jumpToPreview(model, "test", middle, true));
    room.archived = false;
    three.deleted = true;
    assert(!activity.jumpToPreview(model, "test", middle, true));
    three.deleted = false;
    assert(model.activeBuffer == dm.id && model.actions.empty());
    assert(activity.jumpToPreview(model, "test", middle, true));
    assert(model.actions.size() == 1 && model.actions.back().type == "source-jump" &&
           model.actions.back().buffer == room.id && model.actions.back().text == three.id);
    assert(!snapshot(false)["chats"][0].contains("lineTargets"));
    assert(!activity.jumpToPreview(model, "test", middle, true));
    assert(activity.jumpToNextMention(model) && model.actions.back().buffer == muted.id);
    assert(activity.jumpToNextMention(model) && model.actions.back().buffer == room.id);
    room.muted = true;
    assert(activity.target(model, id).empty());
    assert(snapshot(true)["total"] == 1);
    room.muted = false;
    assert(snapshot(true)["chats"][0]["id"] != id);
    assert(model.activeBuffer == dm.id && room.readMarker == "1");
    for (auto &row : room.messages) {
        row.history = true;
        row.storageSequence = 1;
    }
    const auto restored = snapshot(true)["chats"][0];
    assert(restored["lines"] == nlohmann::json::array({"Mara: two", "Mara: three", "Mara: four"}));
    assert(restored["lineTargets"].size() == 3);
    for (auto &row : room.messages)
        if (row.previewOrigin == PreviewOrigin::Chat)
            row.previewOrigin = PreviewOrigin::Legacy;
    const auto migrated = snapshot(true)["chats"][0];
    assert(migrated["lines"] == restored["lines"] &&
           migrated["lineTargets"] == restored["lineTargets"]);
    room.unread = dm.unread = muted.unread = archived.unread = 0;
    room.readMarker = muted.readMarker = "2025-01-01T00:00:00Z";
    model.readAllResult = {7, true};
    const auto afterReadAll = snapshot(false);
    assert(afterReadAll["total"] == 0 &&
           afterReadAll["readAll"] ==
               nlohmann::json({{"chats", 0}, {"requestId", 7}, {"success", true}}));
}

void releaseChecks() {
    const auto fixture = [](std::string_view tag, bool prerelease = false) {
        return "{\"draft\":false,\"prerelease\":" + std::string(prerelease ? "true" : "false") +
               ",\"html_url\":\"https://unrelated.example\",\"tag_name\":\"" + std::string(tag) + "\"}";
    };
    assert(blast::newerRelease("0.10.0", fixture("v0.9.9")).empty());
    assert(blast::newerRelease("0.10.0", fixture("v0.10.0")).empty());
    assert(blast::newerRelease("0.10.0", fixture("0.10.1")) == "0.10.1");
    assert(blast::newerRelease("0.10.0", fixture("v1.0.0")) == "v1.0.0");
    assert(blast::newerRelease("0.10.0", fixture("v1.0.0", true)).empty());
    assert(blast::newerRelease("0.10.0", fixture("v1.0.0-rc.2")).empty());
    assert(blast::newerRelease("0.10.0", "{\"message\":\"Not Found\"}").empty());

    const int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(listener >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
    assert(listen(listener, 1) == 0);
    socklen_t length = sizeof(address);
    assert(getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0);
    const auto proxy = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port));
    assert(setenv("https_proxy", proxy.c_str(), 1) == 0);
    assert(setenv("HTTPS_PROXY", proxy.c_str(), 1) == 0);
    assert(setenv("no_proxy", "", 1) == 0);
    assert(setenv("NO_PROXY", "", 1) == 0);
    blast::ReleaseCheck check;
    check.update(false);
    pollfd incoming{listener, POLLIN, 0};
    assert(poll(&incoming, 1, 150) == 0);
    check.update(true);
    assert(poll(&incoming, 1, 2500) == 1);
    const int request = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
    assert(request >= 0);
    incoming = {request, POLLIN, 0};
    std::string header;
    while (header.find('\n') == header.npos && header.size() < 1024) {
        assert(poll(&incoming, 1, 1000) == 1);
        char buffer[1024];
        const auto count = recv(request, buffer, sizeof(buffer), MSG_DONTWAIT);
        assert(count > 0);
        header.append(buffer, static_cast<std::size_t>(count));
    }
    assert(header.starts_with("CONNECT api.github.com:443 HTTP/"));
    check.update(false);
    close(request);
    close(listener);
}

int main() {
    linkChecks();
    profileChecks();
    activityChecks();
    releaseChecks();
}
