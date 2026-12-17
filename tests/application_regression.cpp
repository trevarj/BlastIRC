#include "../src/application.hpp"
#include "../src/commands.hpp"
#include "../src/irc/protocol.hpp"
#include "../src/irc/sts.hpp"
#include "../src/ui/logic.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <poll.h>
#include <source_location>
#include <sqlite3.h>
#include <stdexcept>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <utility>

namespace blast {
namespace {
// One bounded plaintext peer drives the real worker without a test-side thread.
struct RenameDrainPeer {
    using Clock = std::chrono::steady_clock;
    struct Fd {
        int value = -1;
        ~Fd() {
            if (value >= 0)
                ::close(value);
        }
    } listener, connection;
    string buffered;
    string context;
    int port = 0;
    static void require(bool condition, const char *reason) {
        if (!condition)
            throw std::runtime_error(reason);
    }
    RenameDrainPeer() {
        listener.value = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        require(listener.value >= 0, "Cannot create rename-drain listener");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        require(::bind(listener.value, reinterpret_cast<sockaddr *>(&address), sizeof(address)) ==
                        0 &&
                    ::listen(listener.value, 1) == 0,
                "Cannot bind rename-drain listener");
        socklen_t size = sizeof(address);
        require(::getsockname(listener.value, reinterpret_cast<sockaddr *>(&address), &size) == 0,
                "Cannot read rename-drain port");
        port = ntohs(address.sin_port);
    }
    static void waitFd(int fd, short flags, Clock::time_point deadline) {
        for (;;) {
            require(Clock::now() < deadline, "Rename-drain socket deadline expired");
            const auto remaining =
                std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
            pollfd item{fd, flags, 0};
            const int result = ::poll(&item, 1, std::max(1, static_cast<int>(remaining.count())));
            if (result < 0 && errno == EINTR)
                continue;
            require(result > 0 && !(item.revents & POLLNVAL), "Rename-drain socket wait failed");
            return;
        }
    }
    void accept() {
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        while (connection.value < 0) {
            waitFd(listener.value, POLLIN, deadline);
            connection.value =
                ::accept4(listener.value, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            require(connection.value >= 0 || errno == EINTR || errno == EAGAIN ||
                        errno == EWOULDBLOCK,
                    "Cannot accept rename-drain client");
        }
    }
    void send(const string &line) {
        const string frame = line + "\r\n";
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        size_t offset = 0;
        while (offset < frame.size()) {
            waitFd(connection.value, POLLOUT, deadline);
            const auto result = ::send(connection.value, frame.data() + offset,
                                       frame.size() - offset, MSG_NOSIGNAL);
            if (result > 0)
                offset += static_cast<size_t>(result);
            else
                require(result < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK),
                        "Cannot send rename-drain frame");
        }
    }
    irc::WireMessage read() {
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        for (;;) {
            const auto end = buffered.find("\r\n");
            if (end != string::npos) {
                auto message =
                    irc::parse(std::string_view(buffered).substr(0, end), irc::incomingCoreLimit);
                require(message.has_value(), "Invalid rename-drain client frame");
                buffered.erase(0, end + 2);
                return std::move(*message);
            }
            try {
                waitFd(connection.value, POLLIN, deadline);
            } catch (const std::exception &error) {
                throw std::runtime_error(string(error.what()) +
                                         (context.empty() ? "" : " [" + context + "]"));
            }
            char bytes[4096];
            const auto result = ::recv(connection.value, bytes, sizeof(bytes), 0);
            if (result > 0) {
                buffered.append(bytes, static_cast<size_t>(result));
                require(buffered.size() < 65536, "Rename-drain client frame exceeds test bound");
            } else
                require(result < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK),
                        "Cannot read rename-drain client frame");
        }
    }
    void expect(std::string_view command, std::initializer_list<std::string_view> params) {
        irc::WireMessage message;
        try {
            message = read();
        } catch (const std::exception &error) {
            throw std::runtime_error(string(error.what()) + "; expected " + string(command));
        }
        if (message.command == command &&
            std::equal(message.params.begin(), message.params.end(), params.begin(), params.end()))
            return;
        const auto describe = [](std::string_view name, const auto &values) {
            string text(name);
            text += " [";
            if (name != "CAP" && name != "NICK" && name != "USER" && name != "WHO" &&
                name != "PONG")
                return text + "parameters redacted]";
            for (const auto &value : values) {
                if (text.back() != '[')
                    text += ", ";
                text += '"' + string(value) + '"';
            }
            return text + "]";
        };
        throw std::runtime_error("Unexpected rename-drain client frame: expected " +
                                 describe(command, params) + ", received " +
                                 describe(message.command, message.params));
    }
    void fence() {
        send("PING :rename-drain-fence");
        expect("PONG", {"rename-drain-fence"});
    }
};
} // namespace
struct ApplicationRegression {
    static void completeOwnedHistory(Application &app, Buffer &room, Event event,
                                     const string &owner) {
        event.tags["history-owner"] = owner;
        Application::HistoryPage page;
        page.server = room.server;
        page.buffer = room.id;
        page.session = app.model.networks[room.server].sessionGeneration;
        page.request.target = room.target;
        page.request.requestId = owner;
        page.request.direction = HistoryDirection::Around;
        app.historyPages_[owner] = std::move(page);
        app.activeHistory_[owner] = room.id;
        const auto before = room.messages;
        const auto timestamp = room.lastChatTimestamp;
        const auto sequence = room.lastChatSequence;
        const auto effects = app.model.effects.size();
        app.reduce(event); // Submission labels remain independent of the enclosing page owner.
        assert(room.messages.size() == before.size() && room.lastChatTimestamp == timestamp &&
               room.lastChatSequence == sequence && app.model.effects.size() == effects);
        for (size_t i = 0; i < before.size(); ++i)
            assert(room.messages[i].id == before[i].id &&
                   room.messages[i].label == before[i].label &&
                   room.messages[i].timestamp == before[i].timestamp &&
                   room.messages[i].pending == before[i].pending &&
                   room.messages[i].sendStatus == before[i].sendStatus);
        assert(app.historyPages_.at(owner).events.size() == 1);
        Event end;
        end.type = "history_end";
        end.server = room.server;
        end.target = room.target;
        end.label = owner;
        end.tags = {
            {"history-owner", owner},   {"direction", "around"}, {"count", "1"},
            {"oldest-id", event.id},    {"newest-id", event.id}, {"oldest-time", event.time},
            {"newest-time", event.time}};
        const bool savingAllowed = app.savingAllowed_;
        app.savingAllowed_ = true;
        app.storage_.prune(app.model.settings);
        app.reduce(end);
        app.savingAllowed_ = savingAllowed;
        assert(!app.historyPages_.contains(owner));
    }

    static void repeatSearch() {
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        app.model.settings.retentionDays = 0;
        auto &first = app.buffer("repeat-one", "#source");
        auto &second = app.buffer("repeat-two", "#source");
        Message message;
        message.id = "same-message-id";
        message.nick = "Peer";
        message.reply = "parent-id";
        message.time = "2026-11-01T12:00:00Z";
        message.timestamp = 1793534400;
        message.action = true;
        message.text = "first alpha beta";
        app.insert(first, message, false);
        message.text = "second alpha beta";
        app.insert(second, message, false);
        auto excluded = message;
        excluded.id = "presence-hit";
        excluded.presence = true;
        app.insert(first, excluded, false);
        excluded.id = "pending-hit";
        excluded.presence = false;
        excluded.pending = true;
        app.insert(first, excluded, false);
        const string firstId = first.id, secondId = second.id;
        app.action({"search", firstId, "alpha", {}});
        auto &firstResults = app.buffer(first.server, "*search*", "search");
        assert(firstResults.searchSource == firstId && firstResults.messages.size() == 1);
        const auto searchRow = firstResults.messages.front();
        assert(searchRow.sourceBuffer == firstId && searchRow.sourceServer == first.server &&
               searchRow.sourceTarget == first.target && searchRow.sourceId == message.id &&
               searchRow.text == "first alpha beta" && searchRow.nick == message.nick &&
               searchRow.reply == message.reply && searchRow.time == message.time &&
               searchRow.timestamp == message.timestamp && searchRow.action &&
               !searchRow.presence && !searchRow.pending && firstResults.unread == 0);
        first.draft = "draft survives navigation";
        const auto beforeJump = app.model.pendingSourceJump.revision;
        app.action({"search-jump", firstResults.id, searchRow.id, {}});
        assert(app.model.activeBuffer == firstId && first.draft == "draft survives navigation" &&
               app.model.pendingSourceJump.revision == beforeJump + 1 &&
               app.model.pendingSourceJump.buffer == firstId &&
               app.model.pendingSourceJump.message == message.id);
        app.model.activeBuffer = firstResults.id;
        firstResults.messages.front().text = "forged payload";
        const auto beforeForged = app.model.pendingSourceJump.revision;
        app.action({"search-jump", firstResults.id, searchRow.id, {}});
        assert(app.model.activeBuffer == firstResults.id &&
               app.model.pendingSourceJump.revision == beforeForged);
        firstResults.messages.front() = searchRow;
        firstResults.searchSource.clear();
        app.model.activeBuffer = firstId;
        app.action({"search", firstResults.id, "no matching text", {}});
        assert(app.model.status == "Choose a conversation to search" &&
               firstResults.messages.size() == 1);
        firstResults.searchSource = firstId;
        app.action({"search", secondId, "alpha", {}});
        auto &secondResults = app.buffer(second.server, "*search*", "search");
        assert(secondResults.searchSource == secondId && secondResults.messages.size() == 1);
        // Dialogs capture the active result ID when the user reopens Search.
        app.action({"search", firstResults.id, "beta", {}});
        assert(app.model.activeBuffer == firstResults.id && firstResults.messages.size() == 1 &&
               firstResults.messages.front().text == "first alpha beta" &&
               secondResults.messages.front().text == "second alpha beta");
        app.action({"search", firstResults.id, "no matching text", {}});
        assert(firstResults.messages.empty() && !firstResults.loading);
        app.renameBuffer(firstId, "#renamed");
        const string renamed = "repeat-one/#renamed";
        assert(firstResults.searchSource == renamed);
        app.action({"search", firstResults.id, "alpha", {}});
        assert(firstResults.messages.size() == 1 &&
               firstResults.messages.front().text == "first alpha beta" &&
               firstResults.messages.front().sourceBuffer == renamed &&
               firstResults.messages.front().sourceTarget == "#renamed");
        app.clear(app.findBuffer(renamed));
        app.action({"search", firstResults.id, "alpha", {}});
        assert(firstResults.messages.empty() && firstResults.searchSource == renamed);
        app.model.buffers.erase(renamed);
        app.model.status.clear();
        app.action({"search", firstResults.id, "alpha", {}});
        assert(app.model.status == "Choose a conversation to search" &&
               firstResults.messages.empty() && secondResults.messages.size() == 1);
        firstResults.searchSource = secondId;
        app.action({"search", firstResults.id, "alpha", {}});
        assert(firstResults.messages.empty() && secondResults.messages.size() == 1);
    }
    static void retainedSearchJump() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        auto &source = app.buffer("retained-search", "#source");
        source.draft = "retained draft";
        Message original;
        original.id = "retained-original";
        original.nick = "Peer";
        original.text = "retained unique search text";
        original.time = "2026-11-01T12:00:00Z";
        original.timestamp = 1793534400;
        app.storage_.append(source.id, original);
        assert(source.messages.empty());
        app.action({"search", source.id, "unique search", {}});
        auto &results = app.buffer(source.server, "*search*", "search");
        assert(results.messages.size() == 1 && source.messages.empty());
        const auto revision = app.model.pendingSourceJump.revision;
        app.action({"search-jump", results.id, results.messages.front().id, {}});
        assert(app.model.pendingSourceJump.revision == revision + 1 &&
               app.model.pendingSourceJump.buffer == source.id &&
               app.model.pendingSourceJump.message == original.id &&
               app.model.activeBuffer == source.id && source.draft == "retained draft" &&
               std::any_of(source.messages.begin(), source.messages.end(),
                           [&](const auto &m) { return m.id == original.id; }));
        app.action({"search", source.id, "unique search", {}});
        const string sourceId = source.id;
        const string resultId = results.id;
        const string rowId = results.messages.front().id;
        app.action({"close_buffer", sourceId, {}, {}});
        assert(!app.model.buffers.contains(sourceId));
        const auto closedRevision = app.model.pendingSourceJump.revision;
        app.action({"search-jump", resultId, rowId, {}});
        assert(app.model.buffers.contains(sourceId) && app.model.activeBuffer == sourceId &&
               app.model.pendingSourceJump.revision == closedRevision + 1 &&
               app.model.pendingSourceJump.buffer == sourceId &&
               app.model.pendingSourceJump.message == original.id &&
               std::any_of(app.model.buffers.at(sourceId).messages.begin(),
                           app.model.buffers.at(sourceId).messages.end(),
                           [&](const auto &m) { return m.id == original.id; }));
    }
    static void correlatedSearchHistory() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        auto &source = app.buffer("search-history", "#source");
        source.draft = "pending draft";
        auto &results = app.buffer(source.server, "*search*", "search");
        Event remote;
        remote.type = "action";
        remote.server = source.server;
        remote.target = source.target;
        remote.nick = "Peer";
        remote.id = "remote-id";
        remote.text = "remote hit";
        remote.reply = "remote-parent";
        remote.time = "2026-11-01T12:00:00Z";
        remote.timestamp = 1793534400;
        remote.history = true;
        remote.tags["search"] = "1";
        app.model.activeBuffer = results.id;
        app.searchRequests_[source.server] = {"old-search", source.id, source.server, source.target,
                                              app.model.networks[source.server].sessionGeneration};
        Event searchBegin;
        searchBegin.type = "history_begin";
        searchBegin.server = source.server;
        searchBegin.target = source.target;
        searchBegin.label = "old-search";
        searchBegin.tags["direction"] = "search";
        app.reduce(searchBegin);
        assert(results.loading);
        remote.label = "unrelated-search";
        app.reduce(remote);
        remote.label = searchBegin.label;
        remote.target = "#unrelated";
        app.reduce(remote);
        remote.target = source.target;
        remote.tags["pending"] = "1";
        app.reduce(remote);
        remote.tags.erase("pending");
        assert(results.messages.empty() && source.messages.empty());
        app.reduce(remote);
        assert(results.messages.size() == 1 && results.unread == 0 && source.messages.empty());
        const auto row = results.messages.front();
        assert(row.sourceBuffer == source.id && row.sourceServer == source.server &&
               row.sourceTarget == source.target && row.sourceId == remote.id &&
               row.nick == remote.nick && row.text == remote.text && row.reply == remote.reply &&
               row.time == remote.time && row.timestamp == remote.timestamp && row.history &&
               row.action && !row.presence && !row.pending);
        app.action({"search", source.id, "", {}});
        assert(!results.loading && results.messages.empty());
        searchBegin.type = "history_end";
        app.reduce(searchBegin);
        assert(!results.loading && results.messages.empty());
        results.messages.push_back(row);
        const auto start = [&](const string &label) {
            app.searchJump_ = Application::SearchJump{
                label,         results.id,
                source.id,     source.server,
                source.target, {},
                row,           app.model.networks[source.server].sessionGeneration,
                app.model.now, 0};
            app.activeHistory_[label] = source.id;
            Application::HistoryPage page;
            page.server = source.server;
            page.buffer = source.id;
            page.session = app.model.networks[source.server].sessionGeneration;
            page.request.target = source.target;
            page.request.direction = HistoryDirection::Around;
            page.request.requestId = label;
            app.historyPages_[label] = std::move(page);
            source.loading = true;
        };
        Event end;
        end.type = "history_end";
        end.server = source.server;
        end.target = source.target;
        end.tags["direction"] = "around";
        const auto initialRevision = app.model.pendingSourceJump.revision;
        start("empty");
        end.label = "unrelated";
        app.reduce(end);
        assert(app.searchJump_ && source.loading);
        end.label = "empty";
        app.reduce(end);
        assert(!app.searchJump_ && !source.loading &&
               app.model.pendingSourceJump.revision == initialRevision &&
               app.model.activeBuffer == results.id);
        start("failed");
        end.label = "failed";
        end.tags["error"] = "denied";
        app.reduce(end);
        assert(!app.searchJump_ && !source.loading &&
               app.model.pendingSourceJump.revision == initialRevision);
        end.tags.erase("error");
        // Queue real jump requests without starting the worker; deliver their pages in order below.
        ServerConfig server;
        server.name = source.server;
        app.clients_.emplace(server.name, std::make_unique<NetworkClient>(server, Identity{}));
        auto &network = app.model.networks.at(source.server);
        network.state = "Ready";
        network.caps.insert("draft/chathistory");
        source.joined = true;
        const Action jump{"search-jump", results.id, row.id, {}};
        app.action(jump);
        assert(app.searchJump_ && source.loading);
        const auto retired = app.searchJump_->label;
        Event original = remote;
        original.tags.erase("search");
        original.label = retired;
        app.reduce(original);
        assert(app.historyPages_.at(retired).events.size() == 1);
        app.action(jump);
        assert(app.searchJump_ && app.searchJump_->label != retired && source.loading);
        const auto replacement = app.searchJump_->label;
        assert(!app.historyPages_.contains(retired) && app.historyPages_.contains(replacement));

        end.tags["oldest-id"] = end.tags["newest-id"] = original.id;
        end.tags["oldest-time"] = end.tags["newest-time"] = original.time;
        app.reduce(original); // More retired rows can arrive after the replacement starts.
        end.label = retired;
        app.reduce(end);
        assert(app.searchJump_ && app.searchJump_->label == replacement && source.loading &&
               app.model.pendingSourceJump.revision == initialRevision &&
               app.model.activeBuffer == results.id && source.messages.empty() &&
               !app.storage_.message(source.id, original.id));

        original.label = replacement;
        app.reduce(original);
        assert(app.searchJump_ && app.searchJump_->matches == 0 &&
               app.model.pendingSourceJump.revision == initialRevision);
        end.label = replacement;
        app.reduce(end);
        assert(!app.searchJump_ && !source.loading &&
               app.model.pendingSourceJump.revision == initialRevision + 1 &&
               app.model.pendingSourceJump.message == original.id &&
               app.model.activeBuffer == source.id && source.draft == "pending draft");
        assert(app.storage_.message(source.id, original.id));
        app.model.activeBuffer = results.id;
        start("hidden");
        original.label = "hidden";
        app.reduce(original);
        app.model.settings.foolRules.push_back({row.nick, source.server, FoolDisplay::Hidden});
        app.model.settings.bufferFools[source.id] = true;
        end.label = "hidden";
        app.reduce(end);
        assert(!app.searchJump_ && !source.loading &&
               app.model.pendingSourceJump.revision == initialRevision + 1 &&
               app.model.activeBuffer == results.id);
        app.model.settings.foolRules.clear();
        start("closed");
        const string sourceId = source.id;
        app.action({"close_buffer", sourceId, {}, {}});
        assert(!app.searchJump_ && !app.model.buffers.contains(sourceId));
        const auto closedRevision = app.model.pendingSourceJump.revision;
        original.label = "closed";
        app.reduce(original);
        end.label = "closed";
        app.reduce(end);
        assert(!app.model.buffers.contains(sourceId) &&
               app.model.pendingSourceJump.revision == closedRevision);
    }
    static void privateSojuSearch() {
        const auto setting = [](const char *key) {
            const char *value = std::getenv(key);
            if (!value)
                throw std::runtime_error(string("Missing private fixture setting: ") + key);
            return string(value);
        };
        const auto require = [](bool ok, const string &why) {
            if (!ok)
                throw std::runtime_error(why);
        };
        ServerConfig server;
        server.name = "private-soju-account";
        server.host = setting("BLAST_TEST_HOST");
        require(server.host == "localhost" || server.host == "127.0.0.1",
                "Search probe accepts only private loopback fixtures");
        server.port = std::stoi(setting("BLAST_TEST_PORT"));
        server.tls = true;
        server.bouncer = "soju";
        server.sojuAccount = true;
        Identity identity;
        identity.username = setting("BLAST_TEST_USERNAME");
        identity.username = identity.username.substr(0, identity.username.find('/'));
        identity.nick = setting("BLAST_TEST_NICK");
        identity.password = setting("BLAST_TEST_PASSWORD");
        server.sasl = "PLAIN";
        Application app;
        app.model = Model{};
        app.savingAllowed_ = true;
        app.model.identities = {identity};
        app.model.servers = {server};
        app.connect(server.name);
        string childName;
        set<std::pair<string, string>> initialHistoryEnded;
        size_t searchEnds = 0;
        const auto drain = [&] {
            vector<Event> incoming;
            for (auto &[name, connected] : app.clients_)
                for (auto &event : connected->poll())
                    incoming.push_back(std::move(event));
            for (auto &event : incoming) {
                if (event.type == "history_end" && event.tags["initial"] == "1" &&
                    event.tags["error"].empty())
                    initialHistoryEnded.emplace(event.server, event.target);
                if (event.server == childName && event.type == "history_end" &&
                    event.tags["direction"] == "search")
                    ++searchEnds;
                if (event.type == "history_begin" || event.type == "history_end" ||
                    event.tags.contains("search") || event.type == "error")
                    std::cout << "EVENT " << event.type << " target=" << event.target
                              << " text=" << event.text << " label=" << event.label
                              << " direction=" << event.tags["direction"] << std::endl;
                app.reduce(std::move(event));
            }
            app.scheduleHistory();
        };
        const auto wait = [&](const auto &predicate, const string &why) {
            const auto deadline = RenameDrainPeer::Clock::now() + std::chrono::seconds(20);
            do {
                drain();
                if (predicate())
                    return;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            } while (RenameDrainPeer::Clock::now() < deadline);
            throw std::runtime_error(why + ": " + app.model.status);
        };
        wait(
            [&] {
                for (const auto &profile : app.model.servers)
                    if (profile.sojuParent == server.name) {
                        childName = profile.name;
                        return app.model.networks[childName].state == "Ready";
                    }
                return false;
            },
            "Native Soju account catalog did not produce a ready BOUNCER-bound child");
        require(app.model.networks[server.name].sojuDiscoveryComplete,
                "Native Soju account catalog did not complete");
        require(app.model.networks[childName].caps.contains("soju.im/search"),
                "Native Soju child did not enable soju.im/search");
        auto *client = app.client(childName);
        std::cout << "CAP soju.im/search enabled on native child=" << childName
                  << " parent=" << server.name << " account=" << identity.username << '\n';
        const string channel = setting("BLAST_TEST_CHANNEL");
        const string marker = setting("BLAST_TEST_TOKEN") + " two words; punctuation!";
        const string secondMarker = setting("BLAST_TEST_TOKEN") + " second search; punctuation!";
        auto &source = app.buffer(childName, channel);
        client->command("JOIN " + channel);
        wait([&] { return source.joined; }, "Private child did not join search source");
        wait(
            [&] {
                return initialHistoryEnded.contains({childName, source.target}) &&
                       source.initialHistorySync == HistorySyncState::Idle && !source.loading;
            },
            "JOIN-triggered initial history did not complete before remote-only marker");
        const string beforeMarker = setting("BLAST_TEST_TOKEN") + " before context";
        client->send(channel, beforeMarker);
        wait(
            [&] {
                return std::any_of(
                    source.messages.begin(), source.messages.end(),
                    [&](const auto &m) { return m.text == beforeMarker && !m.pending; });
            },
            "Soju did not acknowledge preceding context");
        client->send(channel, marker);
        wait(
            [&] {
                return std::any_of(source.messages.begin(), source.messages.end(),
                                   [&](const auto &m) { return m.text == marker && !m.pending; });
            },
            "Soju did not acknowledge marker for remote storage");
        client->send(channel, secondMarker);
        wait(
            [&] {
                return std::any_of(
                    source.messages.begin(), source.messages.end(),
                    [&](const auto &m) { return m.text == secondMarker && !m.pending; });
            },
            "Soju did not acknowledge second remote marker");
        app.command(source, "/clear");
        require(source.messages.empty() && app.storage_.history(source.id, 100).empty(),
                "Local source must be empty before remote-only search");
        std::cout << "LOCAL source rows=0; query=" << marker << std::endl;
        app.command(source, "/search " + channel + " " + marker);
        auto &results = app.buffer(childName, "*search*", "search");
        require(results.messages.empty(), "Local fallback masked the remote-only probe");
        wait(
            [&] {
                return std::any_of(
                    results.messages.begin(), results.messages.end(),
                    [&](const auto &m) { return m.text == marker && !m.presence; });
            },
            "Remote-only marker did not reach Core-visible *search* rows");
        require(source.messages.empty(), "SEARCH polluted source history");
        for (const auto &row : results.messages)
            std::cout << "CORE *search* id=" << row.id << " text=" << row.text << '\n';
        wait([&] { return searchEnds == 1 && !results.loading; }, "First search did not complete");
        const string repeatOrigin = app.model.activeBuffer;
        require(repeatOrigin == results.id, "First search did not select result buffer");
        std::cout << "REPEAT search from active result buffer=" << repeatOrigin << std::endl;
        app.action({"search", repeatOrigin, secondMarker, {}});
        wait(
            [&] {
                return std::any_of(
                    results.messages.begin(), results.messages.end(),
                    [&](const auto &m) { return m.text == secondMarker && !m.presence; });
            },
            "Repeat search from active *search* did not reach original conversation");
        wait([&] { return searchEnds == 2 && !results.loading; }, "Repeat search did not complete");
        require(std::none_of(results.messages.begin(), results.messages.end(),
                             [&](const auto &m) { return m.text.find(marker) != string::npos; }),
                "Repeat search retained rows from the previous query");
        app.action({"search", results.id, setting("BLAST_TEST_TOKEN") + " absent-marker", {}});
        wait([&] { return searchEnds == 3 && !results.loading; },
             "Empty repeat search did not complete");
        require(results.messages.empty() && source.messages.empty(),
                "Empty repeat search retained results or polluted source history");
        // Search only supplies a presentation row. The jump must fetch actual
        // surrounding history and retain the source composer draft.
        source.draft = "unsent source draft";
        app.action({"search", results.id, marker, {}});
        wait([&] { return searchEnds == 4 && !results.loading; },
             "Context search did not complete");
        const auto selected = std::find_if(results.messages.begin(), results.messages.end(),
                                           [&](const auto &m) { return m.text == marker; });
        require(selected != results.messages.end() && source.messages.empty(),
                "Context search did not produce a remote-only result");
        const auto revision = app.model.pendingSourceJump.revision;
        app.action({"search-jump", results.id, selected->id, {}});
        wait([&] { return app.model.pendingSourceJump.revision > revision; },
             "Remote-only result did not navigate after AROUND");
        require(app.model.activeBuffer == source.id && source.draft == "unsent source draft" &&
                    app.model.pendingSourceJump.buffer == source.id,
                "Remote jump lost source selection or draft");
        const auto match = std::find_if(source.messages.begin(), source.messages.end(),
                                        [&](const auto &m) { return m.text == marker; });
        require(match != source.messages.end() &&
                    app.model.pendingSourceJump.message == match->id &&
                    std::any_of(source.messages.begin(), source.messages.end(),
                                [&](const auto &m) { return m.text == beforeMarker; }) &&
                    std::any_of(source.messages.begin(), source.messages.end(),
                                [&](const auto &m) { return m.text == secondMarker; }),
                "AROUND did not restore the real selected message and its neighbors");
        client->stop();
        std::cout << "PASS private Soju remote-only multiword punctuation search" << std::endl;
    }
    static void commandArgumentContext() {
        const auto missing = [](std::string_view input, std::string_view kind,
                                std::string_view types = "#&+!") {
            return !missingCommandArguments(input, kind, types).empty();
        };
        for (const auto input :
             {"/me", "/msg", "/query", "/join", "/nick", "/raw", "/quote", "/bouncer",
              "/bouncer bind", "/mode", "/topic", "/search", "/search #room"})
            assert(missing(input, "server"));
        for (const auto input : {"/away",
                                 "/away lunch",
                                 "/connect",
                                 "/disconnect",
                                 "/clear",
                                 "/quit",
                                 "/names",
                                 "/list",
                                 "/who",
                                 "/msg Nick",
                                 "/query Nick",
                                 "/join #room",
                                 "/nick NewNick",
                                 "/raw VERSION",
                                 "/quote VERSION",
                                 "/bouncer bind 42",
                                 "/mode #room",
                                 "/topic #room",
                                 "/search #room words",
                                 "/ME waves"})
            assert(!missing(input, "server"));
        assert(missing("/whois", "channel") && missing("/whois", "server"));
        assert(!missing("/whois", "query") && !missing("/whois Nick", "server"));
        assert(!missing("/part", "channel") && !missing("/part reason", "channel"));
        assert(missing("/part", "query") && missing("/part reason", "server"));
        assert(!missing("/part #room", "server"));
        assert(missing("/kick", "channel") && missing("/kick Nick", "query"));
        assert(missing("/kick #room", "channel") && missing("/kick #room", "server"));
        assert(!missing("/kick Nick", "channel") && !missing("/kick #room Nick", "server"));
        assert(!missing("/part !room", "server", "!"));
        assert(!missing("/kick !room Nick", "server", "!"));
        assert(missing("/part #room", "server", "!"));
        assert(missing("/kick !room", "server", "!"));
        assert(!missing("/unknown", "server"));
        for (const auto &entry : commandCatalog) {
            assert(!entry.name.empty() && !entry.description.empty());
            assert(
                std::count_if(commandCatalog.begin(), commandCatalog.end(), [&](const auto &other) {
                    return commandEqual(entry.name, other.name);
                }) == 1);
        }
    }
    static void operatorCommandsAndQueries(Application &app, RenameDrainPeer &peer,
                                           NetworkClient &client, const string &server,
                                           const string &origin, const string &elsewhere,
                                           const string &target) {
        auto &room = app.model.buffers.at(origin);
        auto &other = app.model.buffers.at(target);
        auto &network = app.model.networks.at(server);
        const auto oldMembers = room.nicks;
        const bool oldJoined = room.joined, otherJoined = other.joined;
        room.joined = other.joined = true;
        room.nicks = {{"Me", "", ""}, {"Alice", "", ""}};
        const auto drain = [&] {
            peer.fence();
            for (const auto &event : client.poll())
                app.reduce(event);
        };
        const auto issue = [&](const string &source, const string &input, std::string_view command,
                               std::initializer_list<std::string_view> params,
                               const std::source_location location =
                                   std::source_location::current()) {
            const auto previous = app.commandOrigins_;
            peer.context = "operatorCommandsAndQueries line " + std::to_string(location.line()) +
                           ": " + input + "; source=" + source + "; expected=" + string(command);
            app.action({"command", source, input, {}});
            peer.context +=
                "; status=" + app.model.status +
                "; open=" + std::to_string(app.model.channelTools.open) +
                "; modesLoading=" + std::to_string(app.model.channelTools.modesLoading) +
                "; modesRequest=" + app.model.channelTools.modesRequest +
                "; bansLoading=" + std::to_string(app.model.channelTools.lists[0].loading) +
                "; bansRequest=" + app.model.channelTools.lists[0].request;
            const auto wire = peer.read();
            assert(wire.command == command && std::equal(wire.params.begin(), wire.params.end(),
                                                         params.begin(), params.end()));
            const auto route = std::find_if(
                app.commandOrigins_.begin(), app.commandOrigins_.end(), [&](const auto &item) {
                    return !previous.contains(item.first) && item.second.buffer == source;
                });
            assert(route != app.commandOrigins_.end() && wire.tags.contains("label"));
            app.model.activeBuffer = elsewhere;
            return std::pair{wire.tags.at("label"), route->first};
        };
        const auto reply = [&](const auto &request, const string &line) {
            peer.send("@label=" + request.first + " " + line);
            drain();
        };
        const auto reject = [&](const string &source, const string &input) {
            const auto pending = app.commandOrigins_.size();
            app.model.status.clear();
            app.action({"command", source, input, {}});
            assert(!app.model.status.empty() && app.commandOrigins_.size() == pending);
            drain();
        };
        const auto response = [&](const auto &request, const string &numeric, vector<string> params,
                                  bool complete = false) {
            Event event;
            event.type = "network";
            event.server = server;
            event.params = std::move(params);
            event.tags = {{"command-id", request.second}, {"command", numeric}};
            if (complete)
                event.tags["command-complete"] = "1";
            return event;
        };

        auto request = issue(origin, "/op", "PRIVMSG", {"ChanServ", "OP #origin Me"});
        assert(room.nicks[0].prefix.empty() && !channelHasPrivilege(network, room.nicks[0], 'o'));
        reply(request, ":ChanServ!service@host NOTICE Me :Access denied");
        assert(room.nicks[0].prefix.empty());
        request = issue(origin, "/requestop #origin OtherServ", "PRIVMSG",
                        {"OtherServ", "OP #origin Me"});
        reply(request, ":OtherServ!service@host NOTICE Me :You are now an operator");
        assert(room.nicks[0].prefix.empty());
        peer.send(":Operator!user@host MODE #origin +o Me");
        drain();
        assert(channelHasStatus(network, room.nicks[0], 'o') &&
               channelHasPrivilege(network, room.nicks[0], 'o'));
        request = issue(origin, "/op", "MODE", {"#origin", "+o", "Me"});
        reply(request, ":server ACK");
        for (const auto &[input, flags, nick] : {std::tuple{"/op Alice", "+o", "Alice"},
                                                 {"/deop", "-o", "Me"},
                                                 {"/voice #origin Alice", "+v", "Alice"},
                                                 {"/devoice", "-v", "Me"}}) {
            request = issue(origin, input, "MODE", {"#origin", flags, nick});
            reply(request, ":server ACK");
        }
        reject(origin, "/halfop Alice");

        peer.send(":server 005 Me CHANMODES=beI,k,l,imnpst :are supported");
        drain();
        assert(channelModeGroup(network, 'b') == 0 && channelModeGroup(network, 'I') == 0);
        peer.send(":server 005 Me PREFIX=(ohv)!%+ CHANMODES=bq,k,l,imnt CASEMAPPING=rfc1459 "
                  ":are supported");
        drain();
        assert(network.prefixModes == "(ohv)!%+" && network.channelModeTypes == "bq,k,l,imnt" &&
               network.caseMapping == "rfc1459");
        assert(room.nicks[0].prefix.empty());
        peer.send(":Operator!user@host MODE #origin +o Me");
        drain();
        assert(channelHasStatus(network, room.nicks[0], 'o') &&
               channelHasPrivilege(network, room.nicks[0], 'h'));
        for (const auto &[input, flags] : {std::pair{"/halfop Alice", "+h"},
                                           {"/dehalfop Alice", "-h"},
                                           {"/quiet *!*@quiet.example", "+q"},
                                           {"/unquiet *!*@quiet.example", "-q"},
                                           {"/ban *!*@ban.example", "+b"},
                                           {"/unban *!*@ban.example", "-b"}}) {
            const bool list = string(input).find("halfop") == string::npos;
            const string mask = string(input).find("quiet") != string::npos ? "*!*@quiet.example"
                                                                            : "*!*@ban.example";
            request = issue(origin, input, "MODE", {"#origin", flags, list ? mask : "Alice"});
            reply(request, ":server ACK");
        }
        network.nick = "[Me]";
        room.nicks[0] = {"{mE}", "", "!"};
        request = issue(origin, "/op [ME]", "MODE", {"#origin", "+o", "[ME]"});
        reply(request, ":server ACK");
        room.nicks[1].name = "{Alice}";
        request = issue(origin, "/op [ALICE]", "MODE", {"#origin", "+o", "[ALICE]"});
        reply(request, ":server ACK");
        peer.send(":server 005 Me CASEMAPPING=ascii :are supported");
        drain();
        request = issue(origin, "/op [ME]", "PRIVMSG", {"ChanServ", "OP #origin [Me]"});
        assert(room.nicks[0].name == "{mE}" && room.nicks[0].prefix == "!" &&
               room.nicks[1].prefix.empty());
        reply(request, ":server ACK");
        reject(origin, "/op [ALICE]");
        room.nicks[1].name = "Alice";
        network.nick = "Me";
        room.nicks[0] = {"Me", "", "!"};
        peer.send(":server 005 Me PREFIX=(qohv)~!%+ :are supported");
        drain();
        reject(origin, "/quiet *!*@quiet.example");
        reject(origin, "/unquiet *!*@quiet.example");
        peer.send(":server 005 Me PREFIX=(ohv)!%+ :are supported");
        drain();

        request = issue(origin, "/ban Alice", "MODE", {"#origin", "+b", "Alice"});
        reply(request, ":server ACK");
        request = issue(origin, "/invite Guest", "INVITE", {"Guest", "#origin"});
        reply(request, ":server ACK");
        request = issue(origin, "/invite #target Guest", "INVITE", {"Guest", "#target"});
        reply(request, ":server ACK");
        request = issue(origin, "/invite Guest #target", "INVITE", {"Guest", "#target"});
        reply(request, ":server ACK");
        const auto beforeKickban = app.commandOrigins_;
        app.action({"command", origin, "/kickban Alice *!*@explicit.example repeated abuse", {}});
        peer.expect("MODE", {"#origin", "+b", "*!*@explicit.example"});
        peer.expect("KICK", {"#origin", "Alice", "repeated abuse"});
        assert(app.commandOrigins_.size() == beforeKickban.size() + 2);
        drain();
        for (const auto &input :
             {string("/kickban Alice"), string("/kickban Missing *!*@explicit.example"),
              string("/unban"), string("/quiet"), string("/unquiet"), string("/ban :trailing"),
              string("/ban mask extra"), string("/op Alice,Bob"), string("/op Alice extra"),
              string("/requestop #origin :BadService"), string("/channeltools #origin extra"),
              string("/invite"), string("/op #missing Alice"),
              string("/ban bad\r\nMODE #origin +o Me"), string("/ban bad\0mask", 14)})
            reject(origin, input);
        room.joined = false;
        reject(origin, "/op");
        reject(origin, "/ban");
        reject(origin, "/channeltools");
        room.joined = true;
        network.state = "Connecting";
        reject(origin, "/requestop");
        reject(origin, "/ban *!*@explicit.example");
        network.state = "Ready";

        request = issue(origin, "/channeltools", "MODE", {"#origin"});
        auto &tools = app.model.channelTools;
        const auto &bans = tools.lists[0];
        assert(tools.open && tools.buffer == origin && tools.server == server &&
               tools.sessionGeneration == network.sessionGeneration && tools.modesLoading &&
               tools.modesRequest == request.second && !tools.modesKnown);
        assert(app.commandOrigins_.at(request.second).channelQuery == "modes" &&
               app.commandOrigins_.at(request.second).channelTarget == "#origin");
        reply(request, ":server 324 Me #origin +ntkl panel-secret 12");
        assert(!tools.modesLoading && tools.modesKnown && tools.modesError.empty() &&
               tools.modes.contains('n') && tools.modes.contains('t') &&
               tools.modes.at('l') == "12" && tools.modes.at('k').empty());
        for (const auto &[id, buffer] : app.model.buffers)
            assert(std::none_of(buffer.messages.begin(), buffer.messages.end(), [](const auto &m) {
                return m.text.find("panel-secret") != string::npos;
            }));
        peer.send(":Operator!user@host MODE #origin +m-t");
        drain();
        assert(tools.modes.contains('m') && !tools.modes.contains('t'));
        request = issue(origin, "/mode #origin +k wire-key-secret", "MODE",
                        {"#origin", "+k", "wire-key-secret"});
        reply(request, ":server 324 Me #origin +ntk correlated-key-secret");
        request = issue(origin, "/mode #origin", "MODE", {"#origin"});
        auto keySnapshot =
            response(request, "324", {"Me", "#origin", "+ntk", "synthetic-key-secret"}, true);
        keySnapshot.target = "#origin";
        keySnapshot.tags["kind"] = "mode";
        keySnapshot.tags["command-response"] = "324 #origin +ntk synthetic-key-secret";
        app.reduce(keySnapshot);
        for (const auto id : {"", "retired-mode-request", "ambiguous-mode-request"}) {
            keySnapshot.tags["command-id"] = id;
            app.reduce(keySnapshot);
        }
        peer.send(":server 324 Me #origin +ntk unsolicited-key-secret");
        drain();
        for (const auto &[id, buffer] : app.model.buffers)
            assert(std::none_of(buffer.messages.begin(), buffer.messages.end(), [](const auto &m) {
                return m.text.find("key-secret") != string::npos;
            }));

        request = issue(origin, "/ban", "MODE", {"#origin", "+b"});
        assert(bans.loading && !bans.known && bans.request == request.second &&
               app.commandOrigins_.at(request.second).channelQuery == "b");
        peer.send("@label=" + request.first + " :server BATCH +operator-bans labeled-response");
        peer.send("@batch=operator-bans :server 367 Me #origin *!*@one.example Setter 123");
        drain();
        assert(bans.loading && bans.entries.empty() && !bans.known);
        peer.send("@batch=operator-bans :server 368 Me #origin :End of ban list");
        peer.send(":server BATCH -operator-bans");
        drain();
        assert(!bans.loading && bans.known && bans.error.empty() &&
               bans.entries.size() == 1 && bans.entries[0].mask == "*!*@one.example" &&
               bans.entries[0].setter == "Setter" && bans.entries[0].timestamp == 123);
        request = issue(origin, "/ban", "MODE", {"#origin", "+b"});
        peer.send("@label=" + request.first + " :server BATCH +operator-ban-race labeled-response");
        peer.send(":Operator!user@host MODE #origin -b *!*@one.example");
        peer.send(":Operator!user@host MODE #origin +b *!*@live-added.example");
        drain();
        assert(bans.loading &&
               std::none_of(bans.entries.begin(), bans.entries.end(),
                            [](const auto &ban) { return ban.mask == "*!*@one.example"; }));
        peer.send("@batch=operator-ban-race :server 367 Me #origin *!*@one.example Setter 123");
        peer.send("@batch=operator-ban-race :server 368 Me #origin :End of ban list");
        peer.send(":server BATCH -operator-ban-race");
        drain();
        assert(bans.known && !bans.loading && bans.error.empty() &&
               bans.entries.size() == 1 && bans.entries[0].mask == "*!*@live-added.example");
        request = issue(origin, "/ban", "MODE", {"#origin", "+b"});
        assert(bans.loading && bans.entries.size() == 1);
        reply(request, ":server 368 Me #origin :End of empty list");
        assert(bans.known && !bans.loading && bans.entries.empty());

        request = issue(origin, "/ban", "MODE", {"#origin", "+b"});
        const auto revision = tools.revision;
        auto foreign = response(request, "367", {"Me", "#origin", "*!*@foreign.example"});
        foreign.server = "wrong-server";
        app.reduce(foreign);
        app.reduce(response(request, "367", {"Me", "#target", "*!*@wrong-channel.example"}));
        auto unknown = response(request, "368", {"Me", "#origin"});
        unknown.tags["command-id"] = "unknown-channel-query";
        app.reduce(unknown);
        assert(tools.revision == revision && bans.entries.empty() && bans.loading &&
               app.commandOrigins_.contains(request.second));
        reply(request, ":server 482 Me #origin :Operator privileges required");
        assert(!bans.loading && !bans.error.empty() && bans.entries.empty());
        request = issue(origin, "/ban", "MODE", {"#origin", "+b"});
        auto timeout = response(request, "", {}, true);
        timeout.tags["kind"] = "command-complete";
        timeout.tags["error"] = "Command response timed out";
        app.reduce(timeout);
        assert(!bans.loading && !bans.error.empty() &&
               !app.commandOrigins_.contains(request.second));
        const auto timedOutRevision = tools.revision;
        app.reduce(response(request, "368", {"Me", "#origin"}, true));
        assert(tools.revision == timedOutRevision && bans.entries.empty());
        request = issue(origin, "/ban", "MODE", {"#origin", "+b"});
        reply(request, ":server ACK");
        assert(!bans.loading && !bans.error.empty());

        peer.send(":server 005 Me CHANMODES=bXIq,k,l,imnt EXCEPTS=X INVEX :are supported");
        peer.send(":Operator!user@host MODE #origin +o Me");
        drain();
        const auto refresh = [&](const string &modes) {
            app.action({"channel-list-refresh", origin, {}, modes, network.sessionGeneration});
            const auto sent = peer.read();
            assert((sent.command == "MODE" &&
                    sent.params == vector<string>{"#origin", "+" + modes.substr(1)}));
            const size_t index = modes.front() == 'e' ? 1 : modes.front() == 'I' ? 2 : 3;
            return std::pair{sent.tags.at("label"), tools.lists[index].request};
        };
        const auto except = refresh("eX");
        const auto invite = refresh("II");
        const auto quiet = refresh("qq");
        app.reduce(response(except, "346", {"Me", "#origin", "*!*@wrong-kind"}));
        app.reduce(response(quiet, "728", {"Me", "#origin", "f", "*!*@wrong-mode"}));
        app.reduce(response(quiet, "728", {"Me", "#elsewhere", "q", "*!*@wrong-room"}));
        app.reduce(response(except, "348", {"Me", "#origin", "*!*@ban-exception", "Setter", "42"}));
        app.reduce(response(quiet, "728", {"Me", "#origin", "q", "*!*@quiet", "Setter", "84"}));
        reply(invite, ":server 347 Me #origin :End of invite exceptions");
        assert(tools.lists[2].known && tools.lists[2].entries.empty());
        assert(tools.lists[1].loading && tools.lists[3].loading);
        reply(quiet, ":server 729 Me #origin q :End of quiet list");
        reply(except, ":server 349 Me #origin :End of ban exceptions");
        assert(tools.lists[1].known && tools.lists[1].entries.size() == 1 &&
               tools.lists[1].entries.front().mask == "*!*@ban-exception");
        assert(tools.lists[3].known && tools.lists[3].entries.size() == 1 &&
               tools.lists[3].entries.front().mask == "*!*@quiet" &&
               tools.lists[3].entries.front().timestamp == 84);
        const Action remove{"channel-list-remove", origin, "*!*@ban-exception", "eX",
                            network.sessionGeneration};
        peer.send(":Operator!user@host MODE #origin -o Me");
        drain();
        const auto beforeUnauthorized = app.commandOrigins_.size();
        app.action(remove);
        drain();
        assert(app.commandOrigins_.size() == beforeUnauthorized);
        peer.send(":Operator!user@host MODE #origin +o Me");
        drain();
        app.action(remove);
        peer.expect("MODE", {"#origin", "-X", "*!*@ban-exception"});
        peer.send(":Operator!user@host MODE #origin -X *!*@ban-exception");
        drain();
        assert(tools.lists[1].entries.empty() && tools.lists[3].entries.size() == 1);
        peer.send(":server 005 Me PREFIX=(qohv)~!%+ :are supported");
        drain();
        assert(!tools.lists[3].known && tools.lists[3].entries.empty() &&
               !channelListMode(network, 'q'));

        const auto staleBans = issue(origin, "/ban", "MODE", {"#origin", "+b"});
        const auto staleModes = issue(origin, "/channeltools", "MODE", {"#origin"});
        request = issue(target, "/channeltools", "MODE", {"#target"});
        const auto switchedRevision = tools.revision;
        app.reduce(response(staleBans, "367", {"Me", "#origin", "*!*@stale.example"}));
        app.reduce(response(staleBans, "368", {"Me", "#origin"}, true));
        app.reduce(response(staleModes, "324", {"Me", "#origin", "+i"}, true));
        assert(tools.buffer == target && tools.modesRequest == request.second &&
               tools.revision == switchedRevision && tools.modesLoading && bans.entries.empty());
        reply(request, ":server 403 Me #target :No such channel");
        assert(!tools.modesLoading && !tools.modesError.empty() && !tools.modesKnown);
        request = issue(target, "/channeltools", "MODE", {"#target"});
        app.reduce(response(request, "324", {"Me", "#target", "+k"}, true));
        assert(!tools.modesLoading && !tools.modesError.empty() && !tools.modesKnown);
        request = issue(target, "/channeltools", "MODE", {"#target"});
        auto modeTimeout = response(request, "", {}, true);
        modeTimeout.tags["kind"] = "command-complete";
        modeTimeout.tags["error"] = "Command response timed out";
        app.reduce(modeTimeout);
        assert(!tools.modesLoading && !tools.modesError.empty() && !tools.modesKnown);
        request = issue(target, "/channeltools", "MODE", {"#target"});
        reply(request, ":server 324 Me #target +");
        assert(tools.modesKnown && !tools.modesLoading && tools.modes.empty());
        request = issue(target, "/channeltools", "MODE", {"#target"});
        other.joined = false;
        app.reduce(response(request, "324", {"Me", "#target", "+i"}, true));
        assert(!tools.modes.contains('i') && !tools.modesLoading && !tools.modesError.empty() &&
               !tools.modesKnown && !app.commandOrigins_.contains(request.second));
        other.joined = true;
        request = issue(target, "/channeltools", "MODE", {"#target"});
        app.action({"command", target, "/list", {}});
        peer.expect("LIST", {});
        auto &directory = app.model.channelDirectory;
        const auto retiredList = directory.request;
        const auto oldSession = network.sessionGeneration;
        Event disconnect;
        disconnect.type = "state";
        disconnect.server = server;
        disconnect.text = "Disconnected";
        app.reduce(disconnect);
        assert(network.state == "Disconnected" && network.sessionGeneration > oldSession);
        assert(channelStatusSupported(network, 'o') && channelStatusSupported(network, 'v') &&
               !channelStatusSupported(network, 'h'));
        assert(channelModeGroup(network, 'b') == 0 && channelModeGroup(network, 'q') == -1);
        assert(!tools.modesLoading && !bans.loading);
        assert(!tools.modesKnown && !bans.known && tools.modes.empty() && bans.entries.empty());
        assert(!app.commandOrigins_.contains(request.second));
        assert(!directory.loading && !directory.entries && !directory.error.empty());
        const auto resetRevision = tools.revision;
        app.reduce(response(request, "324", {"Me", "#target", "+i"}, true));
        assert(tools.revision == resetRevision && tools.modes.empty());
        network.state = "Ready";
        app.action({"command", target, "/list", {}});
        const auto listed = peer.read();
        assert(listed.command == "LIST" && directory.request != retiredList);
        app.reduce(response(std::pair{string{}, retiredList}, "323", {"Me", "Retired"}, true));
        assert(directory.loading && !directory.entries);
        reply(std::pair{listed.tags.at("label"), directory.request}, ":server 323 Me :Empty LIST");
        assert(!directory.loading && directory.entries && directory.entries->empty());
        directory.open = false;
        other.joined = true;
        const auto retiredRequest = request;
        request = issue(target, "/channeltools", "MODE", {"#target"});
        reply(request, ":server 324 Me #target +nt");
        assert(tools.modesKnown && !tools.modesLoading &&
               tools.sessionGeneration == network.sessionGeneration && tools.modes.contains('n') &&
               tools.modes.contains('t'));
        const auto freshRevision = tools.revision;
        app.reduce(response(retiredRequest, "324", {"Me", "#target", "+i"}, true));
        assert(tools.revision == freshRevision && !tools.modes.contains('i'));
        room.joined = oldJoined;
        other.joined = otherJoined;
        room.nicks = oldMembers;
        app.model.channelTools.open = false;
        drain();
    }
    static void unlabeledChannelToolsLifecycle(std::string_view scenario) {
        RenameDrainPeer peer;
        peer.context = "unlabeledChannelToolsLifecycle(" + string(scenario) + "): registration";
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        app.messageCount_ = 0;
        app.model.now = 100;
        app.model.settings.retentionDays = 0;
        Identity identity;
        identity.nick = "Me";
        ServerConfig server;
        server.name = "unlabeled-channel-tools";
        server.host = "127.0.0.1";
        server.port = peer.port;
        server.tls = false;
        app.model.identities = {identity};
        app.model.servers = {server};
        app.clients_[server.name] = std::make_unique<NetworkClient>(server, identity);
        auto &client = *app.clients_.at(server.name);
        client.start();
        peer.accept();
        peer.expect("CAP", {"LS", "302"});
        peer.send(":server CAP * LS :message-tags");
        peer.expect("NICK", {identity.nick});
        peer.expect("USER", {identity.username, "0", "*", identity.realname});
        peer.expect("CAP", {"REQ", "message-tags"});
        peer.send(":server CAP Me ACK :message-tags");
        peer.expect("CAP", {"END"});
        peer.send(":server 001 Me :Welcome");
        peer.send(":server 376 Me :End of MOTD");
        const auto deadline = RenameDrainPeer::Clock::now() + std::chrono::seconds(3);
        while (app.model.networks[server.name].state != "Ready") {
            for (const auto &event : client.poll())
                app.reduce(event);
            RenameDrainPeer::require(RenameDrainPeer::Clock::now() < deadline,
                                     "Unlabeled channel-tools registration deadline expired");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        auto &room = app.buffer(server.name, "#tools");
        room.joined = true;
        room.nicks = {{"Me", "", ""}};
        auto &tools = app.model.channelTools;
        const auto &bans = tools.lists[0];
        string phase = "initial snapshot";
        const auto drain = [&] {
            peer.context =
                "unlabeledChannelToolsLifecycle(" + string(scenario) + "): " + phase + "; draining";
            peer.fence();
            for (const auto &event : client.poll())
                app.reduce(event);
        };
        const auto open = [&] {
            peer.context =
                "unlabeledChannelToolsLifecycle(" + string(scenario) + "): " + phase + "; opening";
            app.action({"channel-tools-open", room.id, {}, {}});
        };
        const auto expectModes = [&] {
            peer.context = "unlabeledChannelToolsLifecycle(" + string(scenario) + "): " + phase +
                           "; expecting MODE #tools; open=" + std::to_string(tools.open) +
                           ", modesLoading=" + std::to_string(tools.modesLoading) +
                           ", modesKnown=" + std::to_string(tools.modesKnown) +
                           ", bansLoading=" + std::to_string(bans.loading);
            const auto wire = peer.read();
            assert(wire.command == "MODE" && wire.params == vector<string>({"#tools"}) &&
                   !wire.tags.contains("label"));
        };
        open();
        expectModes();
        assert(tools.open && tools.modesLoading && !tools.modesKnown);

        if (scenario == "reopen-before-324") {
            phase = "reopening before primary 324";
            const auto originalRequest = tools.modesRequest;
            tools.open = false;
            open();
            drain();
            assert(tools.open && tools.modesLoading && tools.modesRequest == originalRequest);
            peer.send(":server 324 Me #tools +imnl 17");
            drain();
            assert(tools.modesKnown && !tools.modesLoading && tools.modesError.empty() &&
                   tools.modes.size() == 4 && tools.modes.contains('i') &&
                   tools.modes.contains('m') && tools.modes.contains('n') &&
                   tools.modes.at('l') == "17");
            peer.send(":server 329 Me #tools 123");
            drain();
            assert(tools.modesKnown && !tools.modesLoading && tools.modes.at('l') == "17");
            return;
        }
        if (scenario == "closed-324-before-329") {
            phase = "receiving primary 324 while closed";
            tools.open = false;
            peer.send(":server 324 Me #tools +im");
            drain();
            assert(!tools.open && !tools.modesKnown && tools.modes.empty());
            phase = "reopening after discarded 324 before 329";
            open();
            expectModes();
            assert(tools.open && tools.modesLoading && !tools.modesKnown);
            peer.send(":server 324 Me #tools +ntl 23");
            drain();
            assert(tools.modesKnown && !tools.modesLoading && tools.modesError.empty() &&
                   tools.modes.size() == 3 && tools.modes.contains('n') &&
                   tools.modes.contains('t') && tools.modes.at('l') == "23" &&
                   !tools.modes.contains('i') && !tools.modes.contains('m'));
            peer.send(":server 329 Me #tools 123");
            drain();
            assert(tools.modesKnown && !tools.modesLoading && tools.modes.at('l') == "23");
            return;
        }
        assert(scenario == "closed-mid-ban-with-mode-reopen");
        phase = "completing initial mode snapshot";
        peer.send(":server 324 Me #tools +nt");
        peer.send(":server 329 Me #tools 123");
        drain();
        assert(tools.modesKnown && !tools.modesLoading);
        phase = "requesting ban snapshot";
        app.action({"command", room.id, "/ban", {}});
        peer.expect("MODE", {"#tools", "+b"});
        const auto pendingBans = bans.request;
        peer.send(":server 367 Me #tools *!*@before-close.example BeforeSetter 111");
        drain();
        assert(bans.loading && !bans.known && bans.entries.empty());
        phase = "receiving ban row while closed";
        tools.open = false;
        peer.send(":server 367 Me #tools *!*@while-closed.example ClosedSetter 112");
        drain();
        assert(!tools.open && !bans.known && bans.entries.empty() && bans.request == pendingBans);
        phase = "reopening during pending ban snapshot";
        open();
        expectModes();
        assert(tools.modesLoading && bans.loading && !bans.known && bans.entries.empty() &&
               bans.request == pendingBans);
        peer.send(":server 324 Me #tools +imnl 31");
        drain();
        assert(tools.modesKnown && !tools.modesLoading && tools.modesError.empty() &&
               tools.modes.size() == 4 && tools.modes.at('l') == "31" &&
               tools.modes.contains('i') && tools.modes.contains('m'));
        phase = "completing preserved ban snapshot";
        peer.send(":server 368 Me #tools :End of complete retained list");
        peer.send(":server 329 Me #tools 123");
        drain();
        assert(bans.known && !bans.loading && bans.error.empty() &&
               bans.request == pendingBans && bans.entries.size() == 2 &&
               bans.entries[0].mask == "*!*@before-close.example" &&
               bans.entries[0].setter == "BeforeSetter" && bans.entries[0].timestamp == 111 &&
               bans.entries[1].mask == "*!*@while-closed.example" &&
               bans.entries[1].setter == "ClosedSetter" && bans.entries[1].timestamp == 112);
        phase = "refreshing complete ban snapshot";
        app.action({"command", room.id, "/ban", {}});
        peer.expect("MODE", {"#tools", "+b"});
        peer.send(":server 367 Me #tools *!*@complete-one.example SetterOne 222");
        peer.send(":server 367 Me #tools *!*@complete-two.example SetterTwo 333");
        drain();
        assert(bans.loading && bans.known && bans.entries.size() == 2 &&
               bans.entries[0].mask == "*!*@before-close.example" &&
               bans.entries[1].mask == "*!*@while-closed.example");
        peer.send(":server 368 Me #tools :End of complete list");
        drain();
        assert(bans.known && !bans.loading && bans.error.empty() &&
               bans.entries.size() == 2 && bans.entries[0].mask == "*!*@complete-one.example" &&
               bans.entries[0].setter == "SetterOne" && bans.entries[0].timestamp == 222 &&
               bans.entries[1].mask == "*!*@complete-two.example" &&
               bans.entries[1].setter == "SetterTwo" && bans.entries[1].timestamp == 333);
    }
    static void directTransferLifecycle() {
        RenameDrainPeer ircPeer;
        RenameDrainPeer dataPeer;
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        app.model.now = 10;
        const string server = "dcc-regression";
        Identity identity;
        identity.nick = "Me";
        ServerConfig config;
        config.name = server;
        config.host = "127.0.0.1";
        config.port = ircPeer.port;
        config.tls = false;
        app.model.servers = {config};
        app.clients_[server] = std::make_unique<NetworkClient>(config, identity);
        app.clients_.at(server)->start();
        ircPeer.accept();
        ircPeer.expect("CAP", {"LS", "302"});
        ircPeer.send(":server CAP * LS :");
        ircPeer.expect("NICK", {identity.nick});
        ircPeer.expect("USER", {identity.username, "0", "*", identity.realname});
        ircPeer.expect("CAP", {"END"});
        ircPeer.send(":server 001 Me :Welcome");
        ircPeer.send(":server 376 Me :End of MOTD");
        ircPeer.fence();
        auto &network = app.model.networks[server];
        network.state = "Ready";
        network.nick = identity.nick;
        auto &transfers = app.model.dcc.transfers;
        const auto directory = std::filesystem::path(std::getenv("XDG_DATA_HOME")) / server;
        std::filesystem::create_directory(directory);
        const auto source = directory / "source";
        std::ofstream(source) << "sample";
        const auto offer = [&](const string &nick, const string &ctcp, const string &account = {}) {
            Event event;
            event.server = server;
            event.type = "dcc-file";
            event.nick = nick;
            event.text = '\1' + ("DCC " + ctcp) + '\1';
            event.tags["dcc-peer"] = "!person@host";
            if (!account.empty()) event.tags["account"] = account;
            app.reduce(event);
        };
        const auto expectState = [&](uint64_t id, DccState state) {
            assert(transfers.at(id).state == state);
        };
        const auto action = [&](const char *type, uint64_t id) {
            Action result{type, {}, directory, {}, id};
            result.attributes["offer"] = std::to_string(transfers.at(id).offerRevision);
            return result;
        };
        Action send{"dcc-send", server, source, {}};
        send.dccFile = inspectUploadFile(source);
        send.attributes = {{"name", "source"}, {"peer", "Destination"}, {"generation", "0"}};
        app.action(send);
        assert(transfers.empty() && app.model.dcc.status.find("unauthenticated") != string::npos);

        for (int i = 0; i < 32; ++i)
            offer("Stranger", "RSEND unsolicited" + std::to_string(i) + " 6");
        assert(transfers.size() == 16);
        send.attributes["passive"] = "";
        app.action(send);
        const auto outgoing = transfers.rbegin()->first;
        expectState(outgoing, DccState::Waiting);
        const auto readOffer = [&](uint64_t id) {
            ircPeer.expect("PRIVMSG", {"Destination", dcc::wire(app.dccTasks_.at(id).offer)});
            ircPeer.fence();
        };
        readOffer(outgoing);
        const auto token = app.dccTasks_.at(outgoing).offer.token;
        const auto endpoint = std::to_string(dataPeer.port);
        offer("Destination", "SEND source 2130706433 " + endpoint + " 6 " + token);
        expectState(outgoing, DccState::AwaitingEndpoint);
        auto approve = action("dcc-approve-endpoint", outgoing);
        approve.attributes["peer-address"] = "127.0.0.1";
        approve.attributes["peer-port"] = "1";
        app.action(approve);
        expectState(outgoing, DccState::AwaitingEndpoint);
        offer("Destination", "SEND source 2130706433 1 6 " + token);
        assert(transfers.at(outgoing).port == dataPeer.port);
        approve.attributes["peer-port"] = endpoint;
        app.action(approve);
        expectState(outgoing, DccState::Running);
        dataPeer.accept();
        offer("Destination", "REJECT SEND source");
        expectState(outgoing, DccState::Running);
        ::close(std::exchange(dataPeer.connection.value, -1));
        app.action(action("dcc-cancel", outgoing));
        app.model.now += 121;
        app.tickDcc();
        assert(transfers.size() == 1 && transfers.contains(outgoing));
        app.action(send);
        const auto publicOutgoing = transfers.rbegin()->first;
        readOffer(publicOutgoing);
        offer("Destination", "REJECT SEND source"); // Tokenless reject for an earlier offer.
        expectState(publicOutgoing, DccState::Waiting);
        offer("Destination", "SEND source 134744072 20000 6 " + app.dccTasks_.at(publicOutgoing).offer.token);
        expectState(publicOutgoing, DccState::AwaitingEndpoint);
        app.action(action("dcc-cancel", publicOutgoing));

        for (const string kind : {"nick", "quit", "account", "chghost"}) {
            offer("Sender", "RSEND incoming 6");
            const auto incoming = transfers.rbegin()->first;
            auto accept = action("dcc-accept", incoming);
            app.action(accept);
            expectState(incoming, DccState::Offered);
            assert(transfers.at(incoming).detail.find("unauthenticated") != string::npos);
            Event identityChange;
            identityChange.server = server;
            identityChange.nick = "Sender";
            identityChange.type = kind == "nick" || kind == "quit" ? kind : "network";
            identityChange.text = "Replacement";
            identityChange.tags["kind"] = kind;
            app.reduce(identityChange);
            assert(!transfers.contains(incoming));
            accept.attributes["first-peer"] = "";
            app.action(accept);
        }

        const auto activeOffer = "SEND received 2130706433 " + endpoint + " 6";
        offer("Sender", activeOffer);
        const auto incoming = transfers.rbegin()->first;
        auto accept = action("dcc-accept", incoming);
        app.action(accept);
        expectState(incoming, DccState::Offered);
        accept.attributes["peer-address"] = "127.0.0.1";
        accept.attributes["peer-port"] = endpoint;
        app.action(accept);
        dataPeer.accept();
        dataPeer.send("x"); // Three bytes including CRLF; stop before the full six arrive.
        dataPeer.waitFd(dataPeer.connection.value, POLLIN, RenameDrainPeer::Clock::now() +
                                                            std::chrono::seconds(1));
        ::close(std::exchange(dataPeer.connection.value, -1));
        app.dccTasks_.at(incoming).worker->join();
        app.tickDcc();
        expectState(incoming, DccState::Failed);
        assert(transfers.at(incoming).resumable);

        Event change;
        change.server = server;
        change.type = "network";
        change.tags = {{"kind", "isupport"}, {"soju.im/FILEHOST", "https://example.test/upload"}};
        app.reduce(change);
        assert(network.sessionGeneration == 1);
        offer("Sender", activeOffer);
        expectState(incoming, DccState::Offered);
        assert(transfers.at(incoming).resumable);
        change.type = "state";
        change.text = "Disconnected";
        app.reduce(change);
        change.text = "Ready";
        app.reduce(change);
        offer("Sender", activeOffer);
        const auto fresh = transfers.rbegin()->first;
        assert(fresh != incoming && !transfers.at(fresh).resumable && !transfers.at(fresh).bytes);

        const auto waitBound = [&](const string &name) {
            offer("Sender", "RSEND " + name + " 6", "original-account");
            const auto id = transfers.rbegin()->first;
            auto listen = action("dcc-accept", id);
            listen.attributes.insert({{"address", "127.0.0.1"}, {"listen-peer", "127.0.0.1"}, {"first-peer", ""}});
            app.action(listen);
            expectState(id, DccState::Running);
            auto &worker = *app.dccTasks_.at(id).worker;
            const auto deadline = RenameDrainPeer::Clock::now() + std::chrono::seconds(2);
            while (!worker.poll().port && !worker.poll().done) {
                RenameDrainPeer::require(RenameDrainPeer::Clock::now() < deadline, "DCC listener deadline expired");
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            assert(worker.poll().port && !worker.poll().done);
            app.tickDcc();
            ircPeer.expect("WHOIS", {"Sender"});
            return std::pair(id, worker.poll().port);
        };
        const auto connectTo = [](uint16_t port, bool succeeds) {
            const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            assert(fd >= 0);
            sockaddr_in loopback{.sin_family = AF_INET, .sin_port = htons(port),
                                 .sin_addr = {htonl(INADDR_LOOPBACK)}};
            const int status = ::connect(fd, reinterpret_cast<sockaddr *>(&loopback), sizeof(loopback));
            if (succeeds) {
                assert(status == 0);
            } else {
                assert(status == -1 && errno == ECONNREFUSED);
                ::close(fd);
                return -1;
            }
            return fd;
        };
        const auto [rotated, rotatedPort] = waitBound("rotated");
        connectTo(rotatedPort, false);
        ircPeer.send(":server 311 Me Sender newperson host * :A different person");
        ircPeer.send(":server 318 Me Sender :End of WHOIS");
        ircPeer.fence(); // No CTCP listener advertisement before the PONG.
        const auto failureDeadline = RenameDrainPeer::Clock::now() + std::chrono::seconds(2);
        while (!app.dccTasks_.at(rotated).worker->poll().done) {
            RenameDrainPeer::require(RenameDrainPeer::Clock::now() < failureDeadline, "DCC verification did not fail");
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        app.tickDcc();
        expectState(rotated, DccState::Failed);

        const auto [waiting, listenerPort] = waitBound("waiting");
        connectTo(listenerPort, false);
        ircPeer.send(":server 311 Me Sender person host * :Original sender");
        ircPeer.send(":server 330 Me Sender original-account :Logged in as");
        ircPeer.send(":server 318 Me Sender :End of WHOIS");
        ircPeer.expect("PRIVMSG", {"Sender", dcc::wire({dcc::Verb::Receive, false, "waiting",
                                                       "127.0.0.1", {}, listenerPort, 0})});
        ircPeer.fence();
        RenameDrainPeer::Fd connected{connectTo(listenerPort, true)};
        app.savingAllowed_ = true;
        app.action({"clear-local-data", {}, "connections", {}});
        assert(transfers.empty() && app.model.networks.empty());
        connectTo(listenerPort, false);
        RenameDrainPeer::waitFd(connected.value, POLLIN, RenameDrainPeer::Clock::now() + std::chrono::seconds(1));
        char byte = 0;
        assert(::recv(connected.value, &byte, 1, 0) <= 0);
    }

    static void appOriginAfterSwitch() {
        RenameDrainPeer peer;
        Application app; // Destroy the worker before its loopback peer.
        app.model = Model{};
        app.savingAllowed_ = false;
        app.messageCount_ = 0;
        app.model.now = 100;
        app.model.settings.retentionDays = 0;
        Identity identity;
        identity.nick = "Me";
        ServerConfig server;
        server.name = "command-origin";
        server.host = "127.0.0.1";
        server.port = peer.port;
        server.tls = false;
        app.model.identities = {identity};
        app.model.servers = {server};
        app.clients_[server.name] = std::make_unique<NetworkClient>(server, identity);
        auto &client = *app.clients_.at(server.name);
        client.start();
        peer.accept();
        peer.expect("CAP", {"LS", "302"});
        peer.send(":server CAP * LS :message-tags labeled-response batch");
        peer.expect("NICK", {identity.nick});
        peer.expect("USER", {identity.username, "0", "*", identity.realname});
        const auto request = peer.read();
        assert(request.command == "CAP" && request.params.size() == 2 &&
               request.params[0] == "REQ" &&
               request.params[1].find("message-tags") != string::npos &&
               request.params[1].find("labeled-response") != string::npos);
        peer.send(":server CAP Me ACK :message-tags labeled-response batch");
        peer.expect("CAP", {"END"});
        peer.send(":server 001 Me :Welcome");
        peer.send(":server 376 Me :End of MOTD");
        const auto deadline = RenameDrainPeer::Clock::now() + std::chrono::seconds(3);
        while (app.model.networks[server.name].state != "Ready") {
            for (const auto &event : client.poll()) {
                if (event.type == "state" &&
                    (event.text == "Failed" || event.text == "Disconnected"))
                    throw std::runtime_error("Command-origin registration " + event.text);
                app.reduce(event);
            }
            RenameDrainPeer::require(RenameDrainPeer::Clock::now() < deadline,
                                     "Command-origin registration deadline expired");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        app.clear(nullptr);
        const string origin = app.buffer(server.name, "#origin").id;
        const string elsewhere = app.buffer(server.name, "#elsewhere").id;
        const string target = app.buffer(server.name, "#target").id;
        const string utility = app.buffer(server.name, "*server*", "server").id;
        const auto contains = [&](const string &id, std::string_view text) {
            const auto *b = app.findBuffer(id);
            return b && std::any_of(b->messages.begin(), b->messages.end(), [&](const auto &m) {
                       return m.text.find(text) != string::npos;
                   });
        };
        const auto drain = [&] {
            peer.fence();
            for (const auto &event : client.poll())
                app.reduce(event);
        };
        // Exercise composer metadata through the real application/network boundary.
        app.model.settings.typingSend = false;
        peer.send(":Me!u@h JOIN #origin");
        peer.expect("WHO", {"#origin"});
        drain();
        assert(app.model.buffers.at(origin).joined);
        app.savingAllowed_ = true;
        app.model.settings.foolRules.push_back({"ParentNick", server.name, FoolDisplay::Minimized});
        const SendHandoff composer{2};
        Action localReply{"send", origin, "raw reply body", {}};
        localReply.attributes["reply-nick"] = "ParentNick";
        localReply.handoff = composer;
        app.action(localReply);
        const auto replyFrame = peer.read();
        assert(replyFrame.command == "PRIVMSG" &&
               replyFrame.params == vector<string>({"#origin", "ParentNick: raw reply body"}) &&
               !replyFrame.tags.contains("+reply"));
        drain();
        assert(app.model.buffers.at(origin).messages.back().text == "ParentNick: raw reply body" &&
               app.model.buffers.at(origin).messages.back().handoff == composer);
        setFoolRule(app.model, {"ParentNick", server.name, FoolDisplay::Hidden});
        app.model.settings.bufferFools[origin] = true;
        localReply.text = "stale hidden reply";
        app.action(localReply);
        assert(app.model.buffers.at(origin).draft == localReply.text);
        app.model.buffers.at(origin).draft.clear();
        app.model.settings.foolRules.clear();
        app.action({"send", origin, "> first line\n> second line\nmy answer", {}});
        for (const string line : {"> first line", "> second line", "my answer"}) {
            const auto frame = peer.read();
            assert(frame.command == "PRIVMSG" && frame.params == vector<string>({"#origin", line}) &&
                   !frame.tags.contains("+reply"));
        }
        app.action({"send", origin, "**literal by default**", {}});
        peer.expect("PRIVMSG", {"#origin", "**literal by default**"});
        app.action({.type = "command", .buffer = origin, .text = "/format **first**\n$isecond$i",
                    .extra = {}, .handoff = composer});
        peer.expect("PRIVMSG", {"#origin", "\x02" "first\x02"});
        peer.expect("PRIVMSG", {"#origin", "\x1dsecond\x1d"});
        app.model.settings.typedFormatting = TypedFormatting::All;
        app.action({"send", origin, "**automatic**", {}});
        peer.expect("PRIVMSG", {"#origin", "\x02" "automatic\x02"});
        app.command(app.model.buffers.at(origin), "/plain  **untouched**");
        peer.expect("PRIVMSG", {"#origin", " **untouched**"});
        app.action({.type = "command", .buffer = origin, .text = "/msg NickServ IDENTIFY **secret** $b",
                    .extra = {}, .handoff = composer});
        peer.expect("PRIVMSG", {"NickServ", "IDENTIFY **secret** $b"});
        app.command(app.model.buffers.at(app.model.activeBuffer), "/format IDENTIFY **secret** $b");
        peer.expect("PRIVMSG", {"NickServ", "IDENTIFY **secret** $b"});
        app.command(app.model.buffers.at(origin), "/quote PRIVMSG #origin :**raw command**");
        peer.expect("PRIVMSG", {"#origin", "**raw command**"});
        app.model.settings.typedFormatting = TypedFormatting::Off;
        drain();
        const auto handoffFor = [&](const string &id, std::string_view text) {
            const auto &rows = app.model.buffers.at(id).messages;
            const auto row = std::ranges::find(rows, text, &Message::text);
            assert(row != rows.end());
            return row->handoff;
        };
        assert(handoffFor(origin, "\x02" "first\x02") == composer &&
               !handoffFor(origin, "\x1dsecond\x1d"));
        assert(!handoffFor(app.model.activeBuffer, "IDENTIFY **secret** $b") &&
               !handoffFor(origin, "**literal by default**"));
        app.savingAllowed_ = true;
        auto &originChat = app.model.buffers.at(origin);
        originChat.joined = true;
        app.model.activeBuffer = origin;
        app.action({"archive_buffer", origin, "on", {}});
        assert(originChat.archived && originChat.joined && app.model.activeBuffer == utility);
        drain(); // A PART (or any other archive wire command) would fail the PONG fence.
        app.action({"archive_buffer", origin, "off", {}});
        assert(!originChat.archived && originChat.joined);
        assert(app.save());
        Model restart;
        app.storage_.load(restart);
        assert(restart.buffers.at(origin).draft.empty() &&
               std::any_of(restart.buffers.at(origin).messages.begin(),
                           restart.buffers.at(origin).messages.end(), [](const auto &m) {
                               return m.text == "ParentNick: raw reply body" && !m.pending &&
                                      m.sendStatus == SendStatus::Sent && !m.handoff;
                           }));
        Event rejected;
        rejected.type = "error";
        rejected.server = server.name;
        rejected.target = "#origin";
        rejected.label = originChat.messages.back().label;
        rejected.text = "synthetic fallback rejection";
        rejected.tags["send-failed"] = "1";
        rejected.tags["original-text"] = "raw reply body";
        app.reduce(rejected);
        assert(originChat.draft == "raw reply body");
        originChat.draft.clear();
        peer.send(":Me!u@h PART #origin");
        drain();
        assert(!originChat.joined && originChat.nicks.empty());
        app.savingAllowed_ = false;
        // Capture through the public command path, not by seeding the private route map.
        const auto submit = [&](const string &id, const string &input) {
            const auto previous = app.commandOrigins_;
            app.model.activeBuffer = id;
            app.command(app.model.buffers.at(id), input);
            const auto route =
                std::find_if(app.commandOrigins_.begin(), app.commandOrigins_.end(),
                             [&](const auto &item) { return !previous.contains(item.first); });
            assert(route != app.commandOrigins_.end() && route->second.buffer == id);
            const string commandId = route->first;
            const auto wire = peer.read();
            assert(wire.tags.contains("label") && !wire.tags.at("label").empty());
            // Navigation is an independent user action, before the server answers.
            app.model.activeBuffer = elsewhere;
            return std::pair{wire.tags.at("label"), commandId};
        };
        const auto reply = [&](const string &label, const string &line) {
            peer.send("@label=" + label + " " + line);
            drain();
        };

        auto command = submit(origin, "/whois Alice");
        peer.send(":irc.example NOTICE Me :unsolicited-notice");
        peer.send(":irc.example 372 Me :unsolicited-server-line");
        drain();
        assert(contains(utility, "unsolicited-notice") &&
               contains(utility, "unsolicited-server-line"));
        assert(!contains(origin, "unsolicited-") && !contains(elsewhere, "unsolicited-"));
        reply(command.first, ":server 311 Me Alice user host * :origin-whois");
        const auto &profile = app.model.whoisProfile;
        assert(profile.open && !profile.loading && profile.error.empty() &&
               profile.requestId == command.second && profile.server == server.name &&
               profile.target == "Alice" && profile.records.size() == 1);
        assert(profile.records.front().nick == "Alice" &&
               profile.records.front().username == "user" &&
               profile.records.front().host == "host" &&
               profile.records.front().realName == "origin-whois");
        assert(!contains(origin, "origin-whois") && !contains(elsewhere, "origin-whois") &&
               !contains(utility, "origin-whois"));
        assert(app.model.activeBuffer == elsewhere &&
               !app.commandOrigins_.contains(command.second));

        // A real labeled batch preserves parameter boundaries and each result's identity.
        command = submit(origin, "/whois irc.example [Alice],Bob");
        assert(profile.open && profile.loading && profile.records.empty() &&
               profile.requestId == command.second && profile.target == "[Alice],Bob" &&
               profile.sessionGeneration == app.model.networks[server.name].sessionGeneration);
        const auto loadingRevision = profile.revision;
        peer.send("@label=" + command.first + " :server BATCH +profile labeled-response");
        peer.send("@batch=profile :server 311 Me [Alice] alice host-a * :Alice Real Name");
        peer.send("@batch=profile :server 312 Me {aLICE} irc.example :Server with spaces");
        peer.send("@batch=profile :server 330 Me {alice} account-a :is logged in as");
        peer.send("@batch=profile :server 301 Me [ALICE] :Away with spaces");
        peer.send("@batch=profile :server 317 Me [Alice] 42 123456 :seconds idle, signon time");
        peer.send("@batch=profile :server 319 Me [Alice] :@#one +#two");
        peer.send("@batch=profile :server 319 Me {alice} :#three");
        peer.send("@batch=profile :server 313 Me [Alice] :is an IRC operator");
        peer.send("@batch=profile :server 671 Me [Alice] :is using a secure connection");
        peer.send("@batch=profile :server 311 Me Bob bob host-b * :Bob Real Name");
        peer.send("@batch=profile :server 330 Me Bob account-b :is logged in as");
        drain();
        assert(profile.loading && profile.revision > loadingRevision &&
               profile.records.size() == 2);
        const auto &first = profile.records[0];
        const auto &second = profile.records[1];
        assert(first.nick == "[Alice]" && first.username == "alice" && first.host == "host-a" &&
               first.realName == "Alice Real Name" && first.account == "account-a" &&
               first.server == "irc.example" && first.serverInfo == "Server with spaces" &&
               first.away == "Away with spaces" && first.idle == "42" && first.signon == "123456" &&
               first.channels.find("@#one +#two") != string::npos &&
               first.channels.find("#three") != string::npos);
        assert(first.details.size() == 2 &&
               std::any_of(first.details.begin(), first.details.end(),
                           [](const auto &detail) {
                               return detail.find("IRC operator") != string::npos;
                           }) &&
               std::any_of(first.details.begin(), first.details.end(), [](const auto &detail) {
                   return detail.find("secure connection") != string::npos;
               }));
        assert(second.nick == "Bob" && second.username == "bob" && second.host == "host-b" &&
               second.realName == "Bob Real Name" && second.account == "account-b" &&
               second.away.empty() && second.server.empty() && second.channels.empty() &&
               second.details.empty());
        const auto fieldsRevision = profile.revision;
        peer.send(":server BATCH -profile"); // No 318: batch completion is authoritative.
        drain();
        assert(profile.open && !profile.loading && profile.error.empty() &&
               profile.revision > fieldsRevision && !app.commandOrigins_.contains(command.second));
        for (const auto &id : {origin, elsewhere, utility}) {
            assert(!contains(id, "Alice Real Name") && !contains(id, "Bob Real Name") &&
                   !contains(id, "Away with spaces") && !contains(id, "Server with spaces"));
        }

        // Reducer boundary: diagnostics are lossy and must never replace Event.params.
        const auto response = [&](const std::pair<string, string> &request, const string &numeric,
                                  vector<string> params, bool complete = false) {
            Event event;
            event.type = "network";
            event.server = server.name;
            event.params = std::move(params);
            event.tags = {{"command-id", request.second},
                          {"command", numeric},
                          {"command-response", numeric + " forged flattened identity"}};
            if (complete)
                event.tags["command-complete"] = "1";
            return event;
        };
        command = submit(origin, "/whois Params");
        app.reduce(response(command, "311", {"Me", "Params"}));
        assert(profile.records.empty());
        app.reduce(response(command, "311",
                            {"Me", "SomeoneElse", "wrong", "host", "*", "wrong target identity"}));
        assert(profile.records.empty());
        auto parsed =
            response(command, "311",
                     {"Me", "Params", "exact-user", "exact-host", "*", "Real name : with  spaces"});
        auto unrelated = parsed;
        unrelated.tags["command-id"] = "unknown-whois-request";
        app.reduce(unrelated);
        assert(profile.records.empty() && profile.loading);
        app.reduce(parsed);
        assert(profile.records.size() == 1 && profile.records[0].username == "exact-user" &&
               profile.records[0].realName == "Real name : with  spaces");
        const auto parsedRevision = profile.revision;
        auto foreign = response(command, "330", {"Me", "Params", "wrong-account", "logged in"});
        foreign.server = "other-server";
        app.reduce(foreign);
        assert(profile.revision == parsedRevision && profile.records[0].account.empty() &&
               app.commandOrigins_.contains(command.second));
        app.reduce(response(command, "311", {"Me", "Params"}));
        app.reduce(response(command, "317", {"Me", "Params"}));
        assert(profile.records[0].username == "exact-user" && profile.records[0].idle.empty());
        app.reduce(response(command, "317", {"Me", "Params", "7"}));
        assert(profile.records[0].idle == "7" && profile.records[0].signon.empty());
        reply(command.first, ":server ACK");
        assert(!profile.loading && profile.error.empty() && profile.records.size() == 1);
        assert(!contains(origin, "forged flattened identity"));

        // Superseded and explicitly closed profiles cannot be reopened by late output.
        const auto superseded = submit(origin, "/whois Old");
        command = submit(origin, "/whois Current");
        const auto currentRevision = profile.revision;
        reply(superseded.first, ":server 311 Me Old old old-host * :obsolete-identity");
        assert(profile.requestId == command.second && profile.records.empty() &&
               profile.revision == currentRevision && profile.loading);
        app.model.whoisProfile.open = false;
        reply(command.first, ":server 311 Me Current user host * :closed-identity");
        assert(!profile.open && profile.records.empty() && !profile.loading);
        assert(!contains(origin, "obsolete-identity") && !contains(origin, "closed-identity"));

        for (const auto numeric : {"401", "402", "421", "461", "263"}) {
            command = submit(origin, "/whois Missing");
            const string targetParam =
                string(numeric) == "401" || string(numeric) == "402" ? "Missing" : "WHOIS";
            reply(command.first,
                  ":server " + string(numeric) + " Me " + targetParam + " :profile failure detail");
            assert(profile.open && !profile.loading && !profile.error.empty() &&
                   profile.records.empty() && !app.commandOrigins_.contains(command.second));
            assert(!contains(origin, "profile failure detail") &&
                   !contains(utility, "profile failure detail"));
        }
        command = submit(origin, "/whois Partial");
        peer.send("@label=" + command.first + " :server BATCH +profile-fail labeled-response");
        peer.send("@batch=profile-fail :server 311 Me Partial user host * :Partial real name");
        drain();
        assert(profile.loading && profile.records.size() == 1 &&
               profile.records[0].realName == "Partial real name");
        peer.send("@batch=profile-fail :server FAIL WHOIS LOOKUP_FAILED Partial "
                  ":profile lookup denied after partial result");
        peer.send(":server BATCH -profile-fail");
        drain();
        assert(profile.open && !profile.loading &&
               profile.error.find("profile lookup denied after partial result") != string::npos &&
               profile.records.size() == 1 && profile.records[0].realName == "Partial real name" &&
               !app.commandOrigins_.contains(command.second));
        for (const auto &id : {origin, elsewhere, utility})
            assert(!contains(id, "profile lookup denied after partial result") &&
                   !contains(id, "Partial real name"));

        command = submit(origin, "/whois Empty");
        reply(command.first, ":server ACK");
        assert(profile.open && !profile.loading && profile.records.empty());

        // Synthetic timeout has neither a numeric nor 318, but is still terminal.
        command = submit(origin, "/whois TimedOut");
        Event timeout;
        timeout.type = "network";
        timeout.server = server.name;
        timeout.tags = {{"kind", "command-complete"},
                        {"command-id", command.second},
                        {"command-complete", "1"},
                        {"error", "Command response timed out"}};
        app.reduce(timeout);
        assert(profile.open && !profile.loading && !profile.error.empty() &&
               !app.commandOrigins_.contains(command.second));
        const auto timeoutRevision = profile.revision;
        reply(command.first, ":server 311 Me TimedOut late host * :late-timeout-identity");
        assert(profile.revision == timeoutRevision && profile.records.empty() &&
               !contains(origin, "late-timeout-identity"));

        command = submit(origin, "/topic #target");
        reply(command.first, ":server 332 Me #target :actual-target-topic");
        assert(app.model.buffers.at(target).topic == "actual-target-topic");
        assert(app.model.buffers.at(origin).topic.empty());
        assert(contains(origin, "332 #target actual-target-topic"));
        assert(!contains(elsewhere, "actual-target-topic"));
        assert(!contains(target, "actual-target-topic"));
        command = submit(origin, "/topic #target");
        reply(command.first, ":server 331 Me #target :No topic is set");
        assert(app.model.buffers.at(target).topic.empty());
        assert(contains(origin, "331 #target No topic is set"));
        assert(!contains(target, "No topic is set"));

        // Topic protocol events update only header state; existing transcript rows stay intact.
        Message storedTopic;
        storedTopic.id = "stored-topic-announcement";
        storedTopic.nick = "Alice";
        storedTopic.text = "Alice changed the topic: stored older announcement";
        storedTopic.presence = true;
        storedTopic.history = true;
        app.insert(app.model.buffers.at(target), storedTopic, false);
        const auto targetMessages = app.model.buffers.at(target).messages.size();
        peer.send(":server 332 Me #target :initial snapshot");
        drain();
        assert(app.model.buffers.at(target).topic == "initial snapshot");
        assert(app.model.buffers.at(target).messages.size() == targetMessages);
        peer.send(":Alice!user@host TOPIC #target :live topic change");
        drain();
        assert(app.model.buffers.at(target).topic == "live topic change");
        assert(app.model.buffers.at(target).messages.size() == targetMessages);
        assert(!contains(target, "live topic change"));
        peer.send(":server 332 Me #target :refreshed snapshot");
        peer.send(":server 331 Me #target :No topic is set");
        drain();
        assert(app.model.buffers.at(target).topic.empty());
        assert(app.model.buffers.at(target).messages.size() == targetMessages);
        peer.send(":Alice!user@host TOPIC #target :");
        drain();
        assert(app.model.buffers.at(target).topic.empty());
        assert(app.model.buffers.at(target).messages.size() == targetMessages);

        const auto unsolicitedState = app.model.buffers.at(target).historyState;
        app.savingAllowed_ = true; // Completed unsolicited pages use the real writer too.
        peer.send(":server 332 Me #target :current live topic");
        peer.send(":server BATCH +topic-history chathistory #target");
        peer.send("@batch=topic-history :Alice!user@host TOPIC #target :historic topic change");
        peer.send("@batch=topic-history :server 332 Me #target :historic snapshot");
        peer.send("@batch=topic-history :Bob!user@host PRIVMSG #target "
                  ":Alice changed the topic: arbitrary historical chat");
        peer.send("@batch=topic-history :server 331 Me #target :No historic topic");
        drain();
        assert(app.model.buffers.at(target).messages.size() == targetMessages);
        assert(!contains(target, "arbitrary historical chat"));
        peer.send(":server BATCH -topic-history");
        drain();
        const auto &afterUnsolicited = app.model.buffers.at(target).historyState;
        assert(afterUnsolicited.oldest == unsolicitedState.oldest &&
               afterUnsolicited.newest == unsolicitedState.newest &&
               afterUnsolicited.beginning == unsolicitedState.beginning &&
               afterUnsolicited.gaps.size() == unsolicitedState.gaps.size());
        for (size_t i = 0; i < unsolicitedState.gaps.size(); ++i)
            assert(afterUnsolicited.gaps[i].id == unsolicitedState.gaps[i].id &&
                   afterUnsolicited.gaps[i].older == unsolicitedState.gaps[i].older &&
                   afterUnsolicited.gaps[i].newer == unsolicitedState.gaps[i].newer &&
                   afterUnsolicited.gaps[i].unavailable == unsolicitedState.gaps[i].unavailable);
        assert(app.model.buffers.at(target).topic == "current live topic");
        assert(!contains(target, "historic topic change"));
        assert(app.model.buffers.at(target).messages.size() == targetMessages + 1);
        assert(!contains(target, "historic snapshot") && !contains(target, "No historic topic"));
        peer.send(":Bob!user@host PRIVMSG #target :Alice changed the topic: arbitrary chat");
        drain();
        assert(app.model.buffers.at(target).topic == "current live topic");
        const auto &topicMessages = app.model.buffers.at(target).messages;
        assert(std::any_of(topicMessages.begin(), topicMessages.end(), [](const auto &message) {
            return message.nick == "Bob" && !message.presence &&
                   message.text == "Alice changed the topic: arbitrary chat";
        }));
        assert(std::any_of(topicMessages.begin(), topicMessages.end(), [](const auto &message) {
            return message.nick == "Bob" && message.history && !message.presence &&
                   message.text == "Alice changed the topic: arbitrary historical chat";
        }));
        assert(std::any_of(topicMessages.begin(), topicMessages.end(), [&](const auto &message) {
            return message.id == storedTopic.id && message.text == storedTopic.text &&
                   message.presence && message.history;
        }));
        Event unowned;
        unowned.type = "message";
        unowned.server = server.name;
        unowned.target = "#target";
        unowned.label = "arbitrary-unowned-history";
        unowned.id = "must-not-adopt-explicit-label";
        unowned.text = "unknown labeled history must not materialize";
        unowned.history = true;
        app.reduce(unowned);
        assert(!contains(target, unowned.text) &&
               !app.storage_.message(target, unowned.id).has_value());
        app.savingAllowed_ = false;

        command = submit(origin, "/names #target");
        reply(command.first, ":server 353 Me = #target :Alice Bob");
        assert(app.model.buffers.at(target).nicks.size() == 2);
        assert(app.model.buffers.at(origin).nicks.empty());
        assert(contains(origin, "353 = #target Alice Bob"));
        // Complete the actual NAMES snapshot even though the standalone labeled reply completed.
        peer.send(":server 366 Me #target :End of NAMES");
        drain();
        assert(!app.namesInProgress_.contains(target));

        command = submit(origin, "/whois Alice");
        reply(command.first, ":server 301 Me Alice :away-at-lunch");
        const auto &members = app.model.buffers.at(target).nicks;
        const auto alice = std::find_if(members.begin(), members.end(),
                                        [](const auto &nick) { return nick.name == "Alice"; });
        assert(alice != members.end() && alice->away);
        assert(profile.records.size() == 1 && profile.records[0].away == "away-at-lunch" &&
               !contains(origin, "301 Alice away-at-lunch"));

        command = submit(origin, "/mode #target +o Alice");
        reply(command.first, ":Operator!user@host MODE #target +o Alice");
        assert(alice->prefix == "@");
        assert(contains(origin, "MODE #target +o Alice"));
        command = submit(origin, "/mode #target");
        reply(command.first, ":server 324 Me #target +nt");
        assert(alice->prefix == "@" && app.model.buffers.at(origin).nicks.empty());
        assert(contains(origin, "324 #target +nt") && !contains(utility, "324 #target"));
        assert(app.model.activeBuffer == elsewhere);
        const auto beforeAck = app.model.buffers.at(origin).messages.size();
        command = submit(origin, "/raw VERSION");
        reply(command.first, ":server ACK");
        assert(!app.commandOrigins_.contains(command.second) &&
               app.model.buffers.at(origin).messages.size() == beforeAck);

        command = submit(origin, "/whois FileHost");
        peer.send(":server 005 Me soju.im/FILEHOST=https://files.example :are supported");
        drain();
        assert(app.model.networks[server.name].fileHost == "https://files.example" &&
               app.commandOrigins_.contains(command.second));
        reply(command.first, ":server 311 Me FileHost user host * :after-filehost-update");
        assert(profile.records.size() == 1 &&
               profile.records[0].realName == "after-filehost-update" &&
               !contains(origin, "after-filehost-update") &&
               !contains(elsewhere, "after-filehost-update"));
        operatorCommandsAndQueries(app, peer, client, server.name, origin, elsewhere, target);

        auto &directory = app.model.channelDirectory;
        const auto startList = [&](const string &arguments) {
            app.action({"command", origin, "/list " + arguments, {}});
            const auto sent = peer.read();
            assert((sent.command == "LIST" && sent.params == vector<string>{arguments}));
            assert(directory.server == server.name && directory.loading && !directory.request.empty());
            return std::pair{sent.tags.at("label"), directory.request};
        };
        const auto oldList = startList("#old");
        const auto newList = startList("#new");
        assert(oldList.second != newList.second);
        reply(oldList.first, ":server 322 Me #stale 5 :Old directory result");
        const auto row = [&](const string &network, const string &name, const string &count) {
            Event event;
            event.type = "network";
            event.server = network;
            event.tags = {{"command", "322"}, {"command-id", newList.second}};
            event.params = {"Me", name, count, "Synthetic topic"};
            app.reduce(event);
        };
        row("wrong-directory-network", "#foreign", "6");
        row(server.name, "#malformed", "5garbage");
        row(server.name, "#a,#b", "7");
        peer.send("@label=" + newList.first + " :server BATCH +directory labeled-response");
        peer.send("@batch=directory :server 321 Me Channel :Users Name");
        peer.send("@batch=directory :server 322 Me #new 42 :Current directory topic");
        drain();
        assert(directory.loading && !directory.entries);
        for (size_t i = 0; i < channelDirectoryLimit; ++i)
            row(server.name, "#room" + std::to_string(i), "9");
        peer.send("@batch=directory :server 323 Me :End of LIST");
        peer.send(":server BATCH -directory");
        drain();
        assert(!directory.loading && directory.truncated && directory.error.empty() &&
               directory.entries && directory.entries->size() == channelDirectoryLimit &&
               directory.entries->front().name == "#new" && directory.entries->front().users == 42 &&
               directory.entries->front().topic == "Current directory topic");
        const auto beforeJoin = app.commandOrigins_.size();
        app.action({"channel-directory-join", server.name, "#new", oldList.second});
        app.action({"channel-directory-join", server.name, "#absent", newList.second});
        assert(app.commandOrigins_.size() == beforeJoin);
        app.action({"channel-directory-join", server.name, "#new", newList.second});
        peer.expect("JOIN", {"#new"});
        assert(!directory.open);
        const auto refused = startList("#limited");
        reply(refused.first, ":server 416 Me LIST :Too many matches");
        assert(directory.open && !directory.loading && !directory.entries &&
               directory.error == "Too many matches");
        directory.open = false;

        // Remap both a move and a merge while commands are in flight.
        command = submit(origin, "/raw VERSION");
        const string renamed = server.name + "/#renamed";
        app.renameBuffer(origin, "#renamed");
        assert(!app.findBuffer(origin) && app.commandOrigins_.at(command.second).buffer == renamed);
        reply(command.first, ":server 351 Me test.server :after-rename");
        assert(contains(renamed, "after-rename") && !app.findBuffer(origin));
        const string merged = app.buffer(server.name, "#merged").id;
        command = submit(renamed, "/raw VERSION");
        app.renameBuffer(renamed, "#merged");
        assert(!app.findBuffer(renamed) && app.commandOrigins_.at(command.second).buffer == merged);
        reply(command.first, ":server 351 Me test.server :after-merge");
        assert(contains(merged, "after-merge") && contains(merged, "after-rename"));

        command = submit(merged, "/raw VERSION");
        app.action({"close_buffer", merged, {}, {}});
        assert(!app.findBuffer(merged) && !app.commandOrigins_.contains(command.second));
        reply(command.first, ":server 351 Me test.server :after-close");
        assert(!app.findBuffer(merged) && !contains(elsewhere, "after-close"));

        assert(app.buffer(server.name, "#origin").id == origin);
        // Reconnect/failed/disconnect must retire captures, including reuse of the same buffer.
        for (const auto state : {"Connecting", "Disconnected", "Failed"}) {
            // Keep the non-WHOIS origin lifetime regression independent of profiles.
            const auto ordinary = submit(origin, "/raw VERSION");
            command = submit(origin, "/whois Retired");
            const auto generation = app.model.networks[server.name].sessionGeneration;
            Event event;
            event.type = "state";
            event.server = server.name;
            event.text = state;
            app.reduce(event);
            assert(app.model.networks[server.name].sessionGeneration > generation &&
                   !app.commandOrigins_.contains(command.second) &&
                   !app.commandOrigins_.contains(ordinary.second) && !profile.loading);
            const auto retiredRevision = profile.revision;
            reply(command.first, ":server 311 Me Retired user host * :retired-response");
            reply(ordinary.first, ":server 351 Me test.server :retired-version");
            assert(profile.records.empty() && profile.revision == retiredRevision &&
                   !contains(origin, "retired-response") &&
                   !contains(elsewhere, "retired-response") &&
                   !contains(origin, "retired-version") && !contains(elsewhere, "retired-version"));
        }

        // Local validation never enqueues a command or leaves an origin waiting for a reply.
        const auto beforeReject = app.commandOrigins_.size();
        for (const auto input : {"/join", "/kick", "/nick", "/raw", "/msg", "/whois"}) {
            const auto originMessages = app.model.buffers.at(origin).messages.size();
            const auto utilityMessages = app.model.buffers.at(utility).messages.size();
            const auto elsewhereMessages = app.model.buffers.at(elsewhere).messages.size();
            app.model.status.clear();
            app.command(app.model.buffers.at(origin), input);
            assert(!app.model.status.empty() && app.commandOrigins_.size() == beforeReject);
            assert(app.model.buffers.at(origin).messages.size() == originMessages + 1 &&
                   app.model.buffers.at(utility).messages.size() == utilityMessages &&
                   app.model.buffers.at(elsewhere).messages.size() == elsewhereMessages);
        }
        const auto beforeMessages = app.model.buffers.at(origin).messages.size();
        app.command(app.model.buffers.at(origin), "/raw SEARCH #target words");
        assert(app.commandOrigins_.size() == beforeReject + 1);
        app.model.activeBuffer = elsewhere;
        const auto rejectionDeadline = RenameDrainPeer::Clock::now() + std::chrono::seconds(3);
        while (app.commandOrigins_.size() != beforeReject) {
            for (const auto &event : client.poll())
                app.reduce(event);
            RenameDrainPeer::require(RenameDrainPeer::Clock::now() < rejectionDeadline,
                                     "Command-origin local rejection deadline expired");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        assert(app.model.buffers.at(origin).messages.size() == beforeMessages + 1);
        assert(app.model.activeBuffer == elsewhere);
        drain(); // No rejected SEARCH frame may have escaped to the peer.
        // A fully written no-echo reply must not resurrect on a real disconnect/reload.
        app.savingAllowed_ = true;
        app.model.networks[server.name].state = "Ready";
        peer.send(":Me!u@h JOIN #origin");
        peer.expect("WHO", {"#origin"});
        drain();
        assert(app.model.buffers.at(origin).joined);
        localReply.text = "successful noecho reply";
        app.action(localReply);
        peer.expect("PRIVMSG", {"#origin", "ParentNick: successful noecho reply"});
        drain();
        assert(app.model.buffers.at(origin).draft.empty() && app.queuedSends_.empty());
        app.stopClient(server.name);
        assert(app.model.buffers.at(origin).draft.empty());
        assert(app.save());
        app.storage_.load(restart);
        assert(restart.buffers.at(origin).draft.empty() &&
               std::any_of(restart.buffers.at(origin).messages.begin(),
                           restart.buffers.at(origin).messages.end(), [](const auto &m) {
                               return m.text == "ParentNick: successful noecho reply" &&
                                      !m.pending && m.sendStatus == SendStatus::Sent;
                           }));
    }
    static void localOriginErrors() {
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        app.messageCount_ = 0;
        ServerConfig server;
        server.name = "local-origin-errors";
        app.model.servers = {server};
        auto &origin = app.buffer(server.name, "#origin");
        auto &utility = app.buffer(server.name, "*server*", "server");
        auto &elsewhere = app.buffer(server.name, "#elsewhere");
        app.model.activeBuffer = elsewhere.id;
        for (const auto input : {"/connect nonexistent", "/me disconnected action",
                                 "/msg OfflineNick disconnected message"}) {
            const auto before = origin.messages.size();
            const auto utilityBefore = utility.messages.size();
            app.command(origin, input);
            assert(origin.messages.size() == before + 1 && origin.messages.back().presence &&
                   origin.messages.back().text == app.model.status);
            assert(utility.messages.size() == utilityBefore && elsewhere.messages.empty());
            assert(app.model.activeBuffer != origin.id && app.commandOrigins_.empty());
            assert(!app.findBuffer("nonexistent/*server*"));
        }
        assert(origin.draft == "/me disconnected action");
        auto &results = app.buffer(server.name, "*search*", "search");
        const auto counted = app.messageCount_;
        const auto before = results.messages.size();
        app.command(results, "/join");
        assert(results.messages.size() == before + 1 &&
               results.messages.back().text == app.model.status);
        assert(app.messageCount_ == counted && utility.messages.empty() &&
               app.commandOrigins_.empty());
    }
    static void closedQueuedCommandOrigin() {
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        ServerConfig first;
        first.name = "queued-origin-first";
        ServerConfig second;
        second.name = "queued-origin-second";
        app.model.servers = {first, second};
        Identity identity;
        // A client makes accidental fallback observable: JOIN would mutate the first profile
        // and create both a utility buffer and a route, even without starting its transport.
        app.clients_[first.name] = std::make_unique<NetworkClient>(first, identity);
        const string elsewhere = app.buffer(first.name, "#elsewhere").id;
        const string closed = app.buffer(second.name, "#closed").id;
        app.model.activeBuffer = elsewhere;
        app.model.actions = {{"close_buffer", closed, {}, {}},
                             {"command", closed, "/join #wrong-server", {}}};
        app.dispatchActions();
        assert(app.model.actions.empty() && !app.findBuffer(closed));
        assert(!app.findBuffer(first.name + "/*server*") &&
               !app.findBuffer(second.name + "/*server*"));
        assert(!app.findBuffer(first.name + "/#wrong-server") &&
               !app.findBuffer(second.name + "/#wrong-server"));
        assert(app.model.servers[0].channels.empty() && app.model.servers[1].channels.empty());
        assert(app.commandOrigins_.empty() && app.model.activeBuffer == elsewhere);
        assert(app.model.buffers.size() == 1 && !app.model.status.empty());
    }
    static void connectionActionRouting() {
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        app.messageCount_ = 0;
        ServerConfig first;
        first.name = "connection-action-first";
        ServerConfig second;
        second.name = "connection-action-second";
        app.model.servers = {first, second};
        auto &firstRuntime = app.model.networks[first.name];
        auto &secondRuntime = app.model.networks[second.name];
        firstRuntime.state = secondRuntime.state = "Ready";

        app.action({"disconnect", {}, {}, {}});
        assert(firstRuntime.state == "Disconnected" && secondRuntime.state == "Ready");
        assert(app.model.activeBuffer.empty());
        firstRuntime.state = "Ready";

        // Network Settings supplies a qualified utility ID even if no buffer exists.
        const string utility = second.name + "/*server*";
        assert(!app.findBuffer(utility));
        app.action({"disconnect", utility, {}, {}});
        assert(firstRuntime.state == "Ready" && secondRuntime.state == "Disconnected");
        assert(!app.findBuffer(utility));

        secondRuntime.state = "Ready";
        app.model.activeBuffer = app.buffer(first.name, "#elsewhere").id;
        const string closed = app.buffer(second.name, "#closed").id;
        app.model.actions = {{"close_buffer", closed, {}, {}}, {"disconnect", closed, {}, {}}};
        app.dispatchActions();
        assert(app.model.actions.empty() && !app.findBuffer(closed));
        assert(firstRuntime.state == "Ready" && secondRuntime.state == "Ready");
        assert(app.model.status == "Action refers to a closed buffer");

        app.action({"global-mentions", {}, {}, {}});
        assert(app.model.buffers.at(GlobalMentionsBufferId).server.empty());
        app.action({"disconnect", GlobalMentionsBufferId, {}, {}});
        assert(firstRuntime.state == "Ready" && secondRuntime.state == "Ready");
        assert(app.model.activeBuffer == GlobalMentionsBufferId);
        assert(app.model.status == "Choose a network to connect or disconnect");
    }
    static void networkStatusErrors() {
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        ServerConfig parent;
        parent.name = "status-parent";
        parent.sojuAccount = true;
        ServerConfig child;
        child.name = "status-child";
        child.sojuParent = parent.name;
        child.sojuNetworkId = "42";
        app.model.servers = {parent, child};

        Event failure;
        failure.type = "state";
        failure.server = parent.name;
        failure.text = "Failed";
        failure.tags["error"] = "Parent connection rejected";
        app.reduce(failure);
        auto &control = app.model.networks.at(parent.name);
        assert(control.state == "Failed" && control.error == failure.tags.at("error"));
        assert(!app.model.networks.contains(child.name));

        failure.server = child.name;
        failure.tags["error"] = "Child attachment rejected";
        app.reduce(failure);
        auto &live = app.model.networks.at(child.name);
        assert(live.state == "Failed" && live.error == failure.tags.at("error"));
        assert(live.error != control.error);
        assert(app.model.status == live.error);

        app.disconnect(child.name);
        assert(live.state == "Disconnected" && live.error.empty());
        assert(control.state == "Failed" && !control.error.empty());
        // The global report is historical, not the child's current connection error.
        assert(!app.model.status.empty());

        app.reduce(failure);
        app.disconnect(parent.name);
        assert(control.state == "Disconnected" && control.error.empty());
        assert(live.state == "Disconnected" && live.error.empty());
    }
    static void sojuReconnectCatalog() {
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        Identity identity;
        app.model.identities = {identity};
        ServerConfig parent;
        parent.name = "reconnect-parent";
        parent.host = "127.0.0.1";
        parent.port = 9;
        parent.tls = false;
        parent.bouncer = "soju";
        parent.sojuAccount = true;
        ServerConfig child = parent;
        child.name = "retained-offline-deletion";
        child.sojuAccount = false;
        child.sojuParent = parent.name;
        child.sojuNetworkId = "42";
        child.bouncer = "soju:42";
        app.model.servers = {parent, child};
        assert(serverDisplayName(app.model, parent.name) == parent.name);
        assert(serverDisplayName(app.model, "unconfigured-orphan") == "Network");
        app.model.servers[0].alias = "Personal account";
        assert(serverDisplayName(app.model, parent.name) == "Personal account");
        app.model.servers[0].alias.clear();
        auto &room = app.buffer(child.name, "#kept");
        room.draft = "still local";
        auto &control = app.model.networks[parent.name];
        control.sojuSessionKey = sojuSessionKey(parent, identity);
        control.sojuNetworks["42"] = {"42", {{"name", "Deleted while offline"}}};
        control.sojuDiscoveryComplete = true;
        Event state;
        state.type = "state";
        state.server = parent.name;
        state.text = "Connecting";
        app.reduce(state);
        assert(control.sojuNetworks.empty() && !control.sojuDiscoveryComplete);
        state.text = "Ready";
        app.reduce(state);
        assert(!app.client(child.name) && app.model.servers.size() == 2);
        app.connect(child.name); // Explicit attachment cannot bypass current discovery.
        assert(!app.client(child.name));
        control.sojuNetworks["42"] = {"42", {{"state", "connected"}}};
        control.sojuDiscoveryComplete = true;
        app.action({"disconnect", {}, child.name, {}});
        assert(!app.model.servers[1].sojuEnabled);
        assert(control.sojuNetworks.at("42").attributes.at("state") == "connected");
        app.synchronizeSoju(parent.name);
        assert(!app.client(child.name)); // Catalog updates cannot undo a local disconnect.
        assert(serverDisplayName(app.model, child.name) == "Network");
        app.model.settings.retentionDays = 0;
        app.model.networks[child.name].nick = "Me";
        Event incoming;
        incoming.type = "message";
        incoming.server = child.name;
        incoming.target = room.target;
        incoming.nick = "Speaker";
        incoming.text = "Me: retained catalog source";
        incoming.id = "catalog-display-source";
        incoming.timestamp = 1793836800;
        incoming.time = "2026-11-05T00:00:00Z";
        app.reduce(incoming);
        const string roomId = room.id;
        auto assertRouting = [&] {
            assert(app.model.servers.size() == 2 && app.model.servers[1].name == child.name &&
                   app.model.servers[1].sojuParent == parent.name &&
                   app.model.servers[1].sojuNetworkId == "42");
            assert(room.id == roomId && room.server == child.name &&
                   roomId == child.name + "/#kept" && &app.model.buffers.at(roomId) == &room &&
                   !app.client(child.name));
            app.refreshMentions();
            const auto &feed = app.model.buffers.at(GlobalMentionsBufferId);
            const auto source =
                std::find_if(feed.messages.begin(), feed.messages.end(),
                             [&](const auto &message) { return message.sourceId == incoming.id; });
            assert(source != feed.messages.end() && source->sourceBuffer == roomId &&
                   source->sourceServer == child.name && source->sourceTarget == room.target);
            assert(resolveMessageSource(app.model, feed, *source) == &room);
        };
        assertRouting();
        Event row;
        row.type = "network";
        row.server = parent.name;
        row.id = "42";
        row.tags = {{"kind", "bouncer"}, {"name", "Late catalog name"}};
        app.reduce(row);
        assert(serverDisplayName(app.model, child.name) == "Late catalog name");
        assert(app.model.servers[1].alias.empty());
        assertRouting();
        row.tags["name"] = "Renamed network";
        app.reduce(row);
        assert(serverDisplayName(app.model, child.name) == "Renamed network");
        assert(app.model.servers[1].alias.empty());
        assertRouting();
        app.command(room, "/join #other");
        assert(app.model.status == "Not connected to Renamed network" &&
               room.messages.back().text == app.model.status);
        row.tags["name"].clear();
        app.reduce(row);
        assert(serverDisplayName(app.model, child.name) == "Network");
        assert(app.model.servers[1].alias.empty());
        assertRouting();
        app.model.servers[1].alias = "My network";
        row.tags["name"] = "Another catalog name";
        app.reduce(row);
        assert(app.model.servers[1].alias == "My network" &&
               serverDisplayName(app.model, child.name) == "My network");
        assertRouting();
        app.send(room, "offline draft", {}, false, roomId);
        assert(app.model.status == "Not connected to My network" &&
               room.messages.back().text == app.model.status);
        app.connect("unconfigured-orphan", roomId);
        assert(app.model.status == "Unknown server: Network" &&
               room.messages.back().text == app.model.status &&
               !app.model.buffers.contains("unconfigured-orphan/*server*"));
        room.draft = "still local";
        control.sojuDiscoveryComplete = false;
        app.action({"connect", {}, child.name, {}});
        assert(app.model.servers[1].sojuEnabled && !app.client(child.name));
        app.command(room, "/disconnect");
        assert(!app.model.servers[1].sojuEnabled);
        app.command(room, "/connect");
        assert(app.model.servers[1].sojuEnabled && !app.client(child.name));
        assert(control.sojuNetworks.at("42").attributes.at("state") == "connected");
        control.sojuNetworks.clear();
        Event batch;
        batch.type = "network";
        batch.server = parent.name;
        batch.id = "current-empty";
        batch.tags = {{"kind", "bouncer-list"}, {"phase", "begin"}};
        app.reduce(batch);
        batch.tags["phase"] = "end";
        app.reduce(batch);
        assert(control.sojuDiscoveryComplete && app.model.servers.size() == 1);
        assert(!app.client(child.name) && room.draft == "still local");
    }
    static void sojuHierarchy() {
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        app.shuttingDown_ = true; // Reducer checks do not open sockets.
        Identity identity;
        identity.username = "account";
        identity.password = "private";
        app.model.identities = {identity};
        ServerConfig parent;
        parent.name = "account-key";
        parent.host = "bouncer.example";
        parent.bouncer = "soju";
        parent.sasl = "PLAIN";
        ServerConfig child = parent;
        child.name = "stable-old-key";
        child.bouncer = "soju:42";
        child.sojuEnabled = false;
        app.model.servers = {parent, child};
        auto &room = app.buffer(child.name, "#room");
        room.draft = "retain draft";
        room.readMarker = "2026-01-01T00:00:00Z";
        Message old;
        old.id = "retained";
        old.text = "local history";
        room.messages.push_back(old);
        app.adoptSojuProfiles();
        assert(app.model.servers[0].sojuAccount);
        assert(app.model.servers[1].name == "stable-old-key");
        assert(app.model.servers[1].sojuParent == parent.name);
        assert(room.id == "stable-old-key/#room");
        Event row;
        row.type = "network";
        row.server = parent.name;
        row.id = "42";
        row.tags = {{"kind", "bouncer"}, {"name", "Initial"}, {"host", "irc.example"}};
        app.reduce(row);
        row.tags = {{"kind", "bouncer"}, {"state", "connected"}, {"host", ""}};
        app.reduce(row);
        const auto &attrs = app.model.networks[parent.name].sojuNetworks.at("42").attributes;
        assert(attrs.at("name") == "Initial" && attrs.at("state") == "connected");
        assert(!attrs.contains("host"));
        row.server = child.name;
        row.id = "untrusted-child-catalog";
        app.reduce(row);
        assert(app.model.networks[child.name].sojuNetworks.empty());
        auto &control = app.model.networks[parent.name];
        auto &live = app.model.networks[child.name];
        control.state = live.state = "Ready";
        control.saslAuthenticated = live.saslAuthenticated = true;
        app.model.servers[1].sojuEnabled = true;
        auto bindSession = [&] {
            const auto &p = app.model.servers[0];
            ServerConfig resolved = app.model.servers[1];
            resolved.host = p.host;
            resolved.port = p.port;
            resolved.tls = p.tls;
            resolved.identity = p.identity;
            resolved.sasl = p.sasl;
            resolved.password = p.password;
            resolved.sojuTrustedFileHost = p.sojuTrustedFileHost;
            control.sojuSessionKey = sojuSessionKey(p, identity);
            live.sojuSessionKey = sojuSessionKey(resolved, identity);
        };
        bindSession();
        Event support;
        support.type = "network";
        support.server = child.name;
        support.tags = {{"kind", "isupport"},
                        {"soju.im/FILEHOST", "https://files.bouncer.example/upload"}};
        app.reduce(support);
        const auto source = sojuFileHostContext(app.model, child.name);
        assert(source && source->account == "account" && source->password == "private");
        live.fileHost = "https://bouncer.example.evil/upload";
        assert(!sojuFileHostContext(app.model, child.name));
        live.fileHost = "https://user:pass@bouncer.example/upload";
        assert(!sojuFileHostContext(app.model, child.name));
        live.fileHost = "http://bouncer.example/upload";
        assert(!sojuFileHostContext(app.model, child.name));
        live.fileHost = source->endpoint;
        assert(sojuFileHostContextCurrent(app.model, *source));
        ++control.sessionGeneration;
        assert(!sojuFileHostContextCurrent(app.model, *source));
        ++app.model.servers[0].port;
        assert(!sojuFileHostContext(app.model, child.name));
        --app.model.servers[0].port;
        app.model.servers[0].sojuTrustedFileHost = "uploads.example";
        live.fileHost = "https://uploads.example/upload";
        assert(!sojuFileHostContext(app.model, child.name)); // Config edit is not a new session.
        bindSession();
        assert(sojuFileHostContext(app.model, child.name));
        live.fileHost = "https://child.uploads.example/upload";
        assert(!sojuFileHostContext(app.model, child.name));
        app.model.servers[0].host = "::1";
        bindSession();
        live.fileHost = "https://[::1]/upload";
        assert(sojuFileHostContext(app.model, child.name));
        live.fileHost = "https://sub.127.0.0.1/upload";
        assert(!sojuFileHostContext(app.model, child.name));
        app.model.servers[0].host = "bouncer.example";
        bindSession();
        live.fileHost = "https://@bouncer.example/upload";
        assert(!sojuFileHostContext(app.model, child.name));
        support.tags = {{"kind", "isupport"}};
        app.reduce(support);
        app.action({"soju-set-enabled", child.name, "0", {}});
        assert(!app.model.servers[1].sojuEnabled && live.state == "Disconnected");
        assert(control.sojuNetworks.contains("42") && app.model.servers.size() == 2);
        assert(live.fileHost.empty());
        Event batch;
        batch.type = "network";
        batch.server = parent.name;
        batch.id = "catalog-session";
        batch.tags = {{"kind", "bouncer-list"}, {"phase", "begin"}};
        app.reduce(batch);
        assert(!control.sojuDiscoveryComplete);
        batch.tags["phase"] = "end";
        batch.id = "stale-batch";
        app.reduce(batch);
        assert(!control.sojuDiscoveryComplete && control.sojuNetworks.contains("42"));
        batch.id = "catalog-session";
        app.reduce(batch);
        assert(control.sojuDiscoveryComplete && control.sojuNetworks.empty());
        assert(app.model.servers.size() == 1 && !app.model.networks.contains(child.name));
        assert(room.draft == "retain draft" && room.messages.front().id == "retained");
        assert(room.readMarker == "2026-01-01T00:00:00Z");
        row.server = parent.name;
        row.id = "42";
        row.tags = {{"kind", "bouncer"}, {"name", "Reused ID"}};
        app.reduce(row);
        assert(control.sojuNetworks.at("42").attributes.at("name") == "Reused ID");
        assert(room.draft == "retain draft");
        Event connecting;
        connecting.type = "state";
        connecting.server = parent.name;
        connecting.text = "Connecting";
        app.reduce(connecting);
        assert(!control.sojuDiscoveryComplete && !control.saslAuthenticated &&
               control.fileHost.empty());
        ServerConfig duplicate = parent;
        duplicate.name = "ambiguous-parent";
        app.model.servers = {parent, duplicate, child};
        app.adoptSojuProfiles();
        assert(app.model.servers[2].sojuParent.empty());
        ServerConfig sameChild = child;
        sameChild.name = "same-bound-id";
        app.model.servers = {parent, child, sameChild};
        app.adoptSojuProfiles();
        assert(app.model.servers[1].sojuParent.empty() && app.model.servers[2].sojuParent.empty());
        const size_t clients = app.clients_.size();
        app.action({"open-server-log", parent.name, {}, {}});
        assert(app.model.activeBuffer == parent.name + "/*server*");
        assert(app.clients_.size() == clients);
    }
    static void sendDuringOtherChannelHistory() {
        RenameDrainPeer peer;
        Application app;
        app.model = Model{};
        app.model.now = 100;
        app.lastSave_ = app.model.now;
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        app.model.settings.typingSend = false;
        Identity identity;
        identity.nick = "Me";
        ServerConfig server;
        server.name = "history-send";
        server.host = "127.0.0.1";
        server.port = peer.port;
        server.tls = false;
        app.model.servers = {server};
        auto &client =
            *app.clients_.emplace(server.name, std::make_unique<NetworkClient>(server, identity))
                 .first->second;
        client.start();
        peer.accept();
        peer.expect("CAP", {"LS", "302"});
        constexpr auto caps = "batch draft/chathistory echo-message server-time";
        peer.send(string(":server CAP * LS :") + caps);
        peer.expect("NICK", {identity.nick});
        peer.expect("USER", {identity.username, "0", "*", identity.realname});
        peer.expect("CAP", {"REQ", caps});
        peer.send(string(":server CAP Me ACK :") + caps);
        peer.expect("CAP", {"END"});
        peer.send(":server 001 Me :Welcome");
        peer.send(":server 376 Me :End of MOTD");
        const auto drain = [&] { app.drainClients(Application::EventClock::time_point::max()); };
        peer.fence();
        drain();
        auto &room = app.buffer(server.name, "#ready");
        auto &background = app.buffer(server.name, "#sync");
        room.joined = background.joined = true;
        app.model.activeBuffer = room.id;
        HistoryRequest request;
        request.initial = true;
        app.enqueueHistory(background, request);
        peer.expect("CHATHISTORY", {"LATEST", "#sync", "*", "50"});
        peer.send(":server BATCH +sync chathistory #sync");
        peer.send("@batch=sync;msgid=backlog;time=2026-11-01T00:00:00.000Z "
                  ":Other!u@h PRIVMSG #sync :background history");
        peer.fence();
        drain();
        assert(background.initialHistorySync == HistorySyncState::Loading &&
               room.initialHistorySync == HistorySyncState::Idle);

        peer.send(":server BATCH -sync");
        peer.fence();
        auto stagedHistoryEnd = client.poll();
        assert(stagedHistoryEnd.size() == 1 && stagedHistoryEnd.front().type == "history_end");
        app.clientEvents_.emplace(server.name,
                                  Application::ClientEvents{std::move(stagedHistoryEnd)});
        app.model.actions.push_back({"send", room.id, "send without waiting for history", {}});
        app.tick(100, true);
        peer.expect("PRIVMSG", {"#ready", "send without waiting for history"});
        peer.fence();
        if (room.messages.empty())
            app.tick(100, true);
        assert(room.messages.size() == 1 && room.messages.front().id.starts_with("local:") &&
               room.messages.front().text == "send without waiting for history");
        assert(background.initialHistorySync == HistorySyncState::Loading &&
               !app.storage_.message(background.id, "backlog"));

        peer.send("@msgid=send-echo;time=2026-11-01T00:00:01.000Z "
                  ":Me!u@h PRIVMSG #ready :send without waiting for history");
        peer.fence();
        app.tick(100);
        drain();
        assert(room.messages.size() == 1 && room.messages.front().id == "send-echo" &&
               room.messages.front().sendStatus == SendStatus::Confirmed);
        assert(background.initialHistorySync == HistorySyncState::Idle &&
               app.storage_.message(background.id, "backlog"));
    }

    static void sendBeforeJoin() {
        RenameDrainPeer peer;
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.model.settings.typingSend = false;
        app.model.now = app.lastSave_ = 100;
        Identity identity;
        identity.nick = "Me";
        app.model.identities = {identity};
        ServerConfig server;
        server.name = "outbox";
        server.host = "127.0.0.1";
        server.port = peer.port;
        server.tls = false;
        server.channels = {"#room"};
        app.model.servers = {server};
        auto &room = app.buffer(server.name, "#room");
        const auto row = [&](const string &id) -> const Message & {
            const auto found = std::ranges::find(room.messages, id, &Message::id);
            assert(found != room.messages.end());
            return *found;
        };
        const auto submit = [&](std::string_view id, const char *body) {
            Action send{"send", room.id, body, {}};
            send.attributes["local-submission"] = id;
            app.action(send);
        };
        const auto drain = [&] { app.drainClients(Application::EventClock::time_point::max()); };
        const auto fenceSends = [&] {
            peer.send("PING :outbox");
            vector<string> texts;
            for (;;) {
                const auto frame = peer.read();
                if (frame.command == "PONG")
                    return texts;
                if (frame.command == "PRIVMSG")
                    texts.push_back(frame.params.back());
            }
        };
        const string first = string(outboxLabelPrefix) + "first";
        const string second = string(outboxLabelPrefix) + "second";
        submit(first, "expires while joining");
        assert(room.messages.size() == 1 && room.messages.front().id == first &&
               room.messages.front().sendStatus == SendStatus::Waiting);
        app.connect(server.name);
        peer.accept();
        peer.expect("CAP", {"LS", "302"});
        peer.send(":server CAP * LS :echo-message");
        peer.expect("NICK", {identity.nick});
        peer.expect("USER", {identity.username, "0", "*", identity.realname});
        peer.expect("CAP", {"REQ", "echo-message"});
        peer.send(":server CAP Me ACK :echo-message");
        peer.expect("CAP", {"END"});
        peer.send(":server 001 Me :Welcome");
        peer.send(":server 376 Me :End of MOTD");
        assert(fenceSends().empty());
        app.tick(120);
        submit(second, "only once after joining");
        assert(fenceSends().empty());
        assert(!room.joined && room.messages.size() == 2 &&
               room.messages.front().sendStatus == SendStatus::Waiting);
        peer.send(":Me!u@h JOIN #room");
        assert(fenceSends().empty());
        drain();
        assert(room.joined);
        app.tick(130);
        assert(row(first).sendStatus == SendStatus::Failed);
        for (;;) {
            const auto frame = peer.read();
            if (frame.command != "PRIVMSG")
                continue;
            assert(frame.params == vector<string>({"#room", "only once after joining"}));
            break;
        }
        peer.send("@msgid=exact-second :Me!u@h PRIVMSG #room :only once after joining");
        assert(fenceSends().empty());
        drain();
        assert(row("exact-second").sendStatus == SendStatus::Confirmed);
        app.action({"retry-send", room.id, {}, first});
        app.tick(131);
        peer.expect("PRIVMSG", {"#room", "expires while joining"});
        assert(fenceSends().empty());
        drain();
        app.tick(162);
        assert(row(first).sendStatus == SendStatus::Unknown);
        app.action({"retry-send", room.id, {}, first});
        app.tick(163);
        assert(fenceSends().empty());
        app.action({"delete-send", room.id, {}, first});
        assert(std::ranges::find(room.messages, first, &Message::id) == room.messages.end());
        assert(row("exact-second").sendStatus == SendStatus::Confirmed);

        peer.send(":server CAP Me DEL :echo-message");
        assert(fenceSends().empty());
        app.tick(164);
        const string split = string(outboxLabelPrefix) + "split";
        const string after = string(outboxLabelPrefix) + "after";
        submit(split, "part one\npart two");
        submit(after, "after both parts");
        app.tick(165);
        peer.expect("PRIVMSG", {"#room", "part one"});
        peer.expect("PRIVMSG", {"#room", "part two"});
        assert(fenceSends().empty());
        drain();
        app.tick(166);
        peer.expect("PRIVMSG", {"#room", "after both parts"});
        assert(fenceSends().empty());
        drain();
        app.tick(167);
        const auto splitRow = std::ranges::find(room.messages, split, &Message::id);
        assert(splitRow != room.messages.end() && splitRow->text == "part one");
        const auto part = std::next(splitRow);
        assert(part->id == split + ".part1" && part->text == "part two" &&
               std::next(part)->id == after);
        Event disconnect;
        disconnect.server = server.name;
        disconnect.tags["unconfirmed"] = "1";
        app.failSends(disconnect, "Synthetic broad disconnect");
        assert(row(split).sendStatus == SendStatus::Sent &&
               row(after).sendStatus == SendStatus::Sent);
        Event rejected = disconnect;
        rejected.type = "error";
        rejected.label = after;
        rejected.tags["send-failed"] = "1";
        rejected.text = "Synthetic matching rejection";
        app.reduce(rejected);
        assert(row(after).sendStatus == SendStatus::Unknown &&
               row(split).sendStatus == SendStatus::Sent &&
               row("exact-second").sendStatus == SendStatus::Confirmed);
        app.action({"retry-send", room.id, {}, after});
        app.flushWaitingSends();
        assert(fenceSends().empty());

        const string unwritten = string(outboxLabelPrefix) + "part-race";
        submit(unwritten, "only after explicit retry");
        peer.send(":Me!u@h PART #room");
        assert(fenceSends().empty()); // The worker knows before the model drains its PART.
        assert(room.joined);
        app.flushWaitingSends();
        assert(fenceSends().empty());
        drain();
        app.tick(168);
        assert(!room.joined && row(unwritten).sendStatus == SendStatus::Failed);
        peer.send(":Me!u@h JOIN #room");
        assert(fenceSends().empty());
        app.tick(169);
        assert(room.joined && row(unwritten).sendStatus == SendStatus::Failed);
        app.action({"retry-send", room.id, {}, unwritten});
        app.tick(170);
        peer.expect("PRIVMSG", {"#room", "only after explicit retry"});
        assert(fenceSends().empty());
        drain();
        app.tick(171);
        assert(row(unwritten).sendStatus == SendStatus::Sent);

        const string changed = string(outboxLabelPrefix) + "another-network";
        submit(changed, "must not cross profiles");
        app.model.servers.front().host = "localhost";
        app.tick(172);
        assert(row(changed).sendStatus == SendStatus::Failed && fenceSends().empty());
    }

    static void sendOnDiscoveredSojuChild() {
        RenameDrainPeer peer;
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        app.model.settings.typingSend = false;
        app.model.now = app.lastSave_ = 100;
        Identity account;
        account.name = "fixture-account";
        account.nick = "Me";
        account.username = "fixture";
        account.password = "fixture-only";
        app.model.identities = {Identity{}, account};
        ServerConfig root;
        root.name = "outbox-soju";
        root.host = "127.0.0.1";
        root.port = peer.port;
        root.tls = false;
        root.identity = account.name;
        root.sasl = "PLAIN";
        root.bouncer = "soju";
        root.sojuAccount = true;
        app.model.servers = {root};
        auto &control = app.model.networks[root.name];
        control.state = "Ready";
        control.saslAuthenticated = true;
        control.sojuDiscoveryComplete = true;
        control.sojuSessionKey = sojuSessionKey(root, account);
        control.sojuNetworks["42"] = {"42", {{"host", "irc.fixture.invalid"}}};
        app.synchronizeSoju(root.name);
        assert(app.model.servers.size() == 2 && app.model.servers.back().identity.empty());
        const string child = app.model.servers.back().name;
        auto &room = app.buffer(child, "#room");
        const auto drain = [&] { app.drainClients(Application::EventClock::time_point::max()); };
        const auto submit = [&](const char *id, const char *body) {
            Action send{"send", room.id, body, {}};
            send.attributes["local-submission"] = string(outboxLabelPrefix) + id;
            app.action(send);
        };
        const auto row = [&](const char *id) -> const Message & {
            const auto found =
                std::ranges::find(room.messages, string(outboxLabelPrefix) + id, &Message::id);
            assert(found != room.messages.end());
            return *found;
        };
        const auto welcome = [&] {
            peer.send(":server CAP * LS :sasl=PLAIN soju.im/bouncer-networks");
            peer.expect("NICK", {account.nick});
            peer.expect("USER", {account.username, "0", "*", account.realname});
            peer.expect("CAP", {"REQ", "sasl soju.im/bouncer-networks"});
            peer.send(":server CAP Me ACK :sasl soju.im/bouncer-networks");
            peer.expect("AUTHENTICATE", {"PLAIN"});
            peer.send("AUTHENTICATE +");
            const auto credentials = peer.read();
            assert(credentials.command == "AUTHENTICATE" && credentials.params.size() == 1);
            peer.send(":server 903 Me :Authenticated");
            peer.expect("BOUNCER", {"BIND", "42"});
            peer.expect("CAP", {"END"});
            peer.send(":server 001 Me :Welcome");
            peer.send(":server 376 Me :End of MOTD");
            peer.fence();
            drain();
            assert(app.model.networks.at(child).state == "Ready" && !room.joined);
        };
        const auto join = [&] {
            peer.send(":Me!u@h JOIN #room");
            peer.expect("WHO", {"#room"});
            peer.fence();
            drain();
            assert(room.joined);
        };
        peer.accept();
        peer.expect("CAP", {"LS", "302"});
        welcome();
        join();
        submit("soju-ready", "Joined Soju child");
        app.tick(100);
        peer.expect("PRIVMSG", {"#room", "Joined Soju child"});
        peer.fence();
        drain();
        assert(room.draft.empty() && row("soju-ready").sendStatus == SendStatus::Sent);

        ::close(std::exchange(peer.connection.value, -1));
        peer.accept();
        peer.expect("CAP", {"LS", "302"});
        drain();
        assert(!room.joined);
        submit("soju-rejoin", "Wait for the new join");
        assert(row("soju-rejoin").sendStatus == SendStatus::Waiting);
        welcome();
        app.tick(101);
        peer.fence();
        assert(row("soju-rejoin").sendStatus == SendStatus::Waiting);
        join();
        app.tick(102);
        peer.expect("PRIVMSG", {"#room", "Wait for the new join"});
        peer.fence();
        drain();
        assert(row("soju-rejoin").sendStatus == SendStatus::Sent);

        submit("soju-reconfigured", "Keep bound to the submitted identity");
        app.model.identities.back().passwordRef = "opaque-fixture-reference";
        app.tick(103);
        peer.fence();
        assert(row("soju-reconfigured").sendStatus == SendStatus::Failed && room.draft.empty());
    }

    static void outboxCapacityKeepsFailedRows() {
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        app.model.identities = {Identity{}};
        ServerConfig server;
        server.name = "outbox-capacity";
        app.model.servers = {server};
        app.model.now = 100;
        auto &first = app.buffer(server.name, "#first");
        auto &other = app.buffer(server.name, "#other");
        first.draft = "Original draft";
        for (int i = 0; i < 64; ++i)
            app.action({"send", first.id, "Offline " + std::to_string(i), {}});
        assert(first.messages.size() == 64);
        app.model.now = 130;
        app.flushWaitingSends();
        const auto failed = first.messages.front().id;
        app.action({"send", other.id, "New message", {}});
        assert(other.draft == "New message" && first.draft == "Original draft" &&
               app.model.status.find("clear failed messages") != string::npos &&
               first.messages.size() == 64 && first.messages.front().id == failed &&
               first.messages.front().sendStatus == SendStatus::Failed);
        app.action({"delete-send", first.id, {}, failed});
        app.action({"send", other.id, "After clearing one row", {}});
        assert(other.messages.size() == 1 &&
               other.messages.back().sendStatus == SendStatus::Waiting &&
               other.messages.back().text == "After clearing one row");
    }

    static void activeHistoryKeepsOutgoingTail() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.model.identities = {Identity{}};
        ServerConfig profile;
        profile.name = "outbox-history-tail";
        app.model.servers = {profile};
        auto &room = app.buffer(profile.name, "#room");
        app.model.activeBuffer = room.id;
        app.storage_.prune(app.model.settings);
        constexpr auto localTime = "2026-11-01T12:00:00Z";
        const auto stamp = irc::parseTimestampParts(localTime)->seconds;
        vector<string> labels;
        for (int i = 0; i < 8; ++i) {
            Action submit{"send", room.id, "Outgoing " + std::to_string(i), {}};
            labels.push_back(string(outboxLabelPrefix) + "tail-" + std::to_string(i));
            submit.attributes["local-submission"] = labels.back();
            app.action(submit);
            auto &local = room.messages.back();
            assert(local.time.empty() && local.id == labels.back());
            local.timestamp = stamp;
            if (i < 4) {
                local.pending = false;
                local.sendStatus = SendStatus::Sent;
            }
        }
        Application::HistoryPage page;
        page.server = room.server;
        page.buffer = room.id;
        page.request.target = room.target;
        page.request.initial = true;
        page.request.direction = HistoryDirection::Latest;
        const auto make = [&](string id, string time) {
            Event row;
            row.type = "message";
            row.server = room.server;
            row.target = room.target;
            row.nick = "Peer";
            row.id = row.text = std::move(id);
            row.time = std::move(time);
            row.timestamp = irc::parseTimestampParts(row.time)->seconds;
            row.history = true;
            return row;
        };
        for (int i = 0; i < 49; ++i)
            page.events.push_back(make("replayed-" + std::to_string(i), "2026-11-01T11:00:00Z"));
        Event end;
        end.tags = {{"direction", "latest"}, {"count", "49"}};
        app.applyHistoryPage(page, end);
        assert(room.messages.size() == 49 + labels.size() &&
               room.messages.front().id == "replayed-0" && room.messages[48].id == "replayed-48");
        for (size_t i = 0; i < labels.size(); ++i)
            assert(room.messages[49 + i].id == labels[i] && room.messages[49 + i].time.empty());
        page.events = {make("later-catchup", "2026-11-01T13:00:00Z")};
        end.tags["count"] = "1";
        app.applyHistoryPage(page, end);
        assert(room.messages.back().id == "later-catchup" &&
               room.messages[room.messages.size() - 2].id == labels.back());
    }

    static void sendStatuses() {
        Application app;
        app.model = Model{};
        app.messageCount_ = 0;
        app.activity_.clear();
        app.savingAllowed_ = false;
        app.model.now = 100;
        app.model.settings.retentionDays = 0;
        app.model.networks["send-status"].nick = "Me";
        app.model.networks["other-send-status"].nick = "Me";
        auto &room = app.buffer("send-status", "#status");
        auto &other = app.buffer("other-send-status", "#status");
        app.model.activeBuffer = room.id;

        Event admission;
        admission.type = "message";
        admission.server = room.server;
        admission.target = room.target;
        admission.nick = "Me";
        admission.timestamp = 1770000000;
        admission.text = "queued submission";
        admission.label = "status-submission";
        admission.own = true;
        admission.tags["pending"] = "1";
        app.reduce(admission);
        assert(room.messages.size() == 1 && room.messages.front().pending &&
               room.messages.front().sendStatus == SendStatus::Queued);
        const string localId = room.messages.front().id;
        assert(localId.starts_with("local:"));

        Event otherAdmission = admission;
        otherAdmission.server = other.server;
        app.reduce(otherAdmission);
        assert(other.messages.size() == 1 &&
               other.messages.front().sendStatus == SendStatus::Queued);

        // Time only ends the visual pending hint, never proves a socket write.
        app.tick(102);
        assert(!room.messages.front().pending &&
               room.messages.front().sendStatus == SendStatus::Queued);
        app.tick(132);
        assert(!app.pending_.contains(room.id + "\n" + localId) &&
               room.messages.front().sendStatus == SendStatus::Queued);

        Event sent;
        sent.type = "sent";
        sent.server = room.server;
        sent.target = room.target;
        sent.label = "unrelated-label";
        const auto revision = room.messagesRevision;
        app.reduce(sent);
        sent.label.clear();
        app.reduce(sent);
        sent.label = admission.label;
        sent.server = "unrelated-server";
        app.reduce(sent);
        assert(room.messages.size() == 1 && room.messages.front().id == localId &&
               room.messages.front().sendStatus == SendStatus::Queued &&
               room.messagesRevision == revision);
        sent.server = room.server;
        app.reduce(sent);
        assert(room.messages.size() == 1 && room.messages.front().sendStatus == SendStatus::Sent &&
               other.messages.front().sendStatus == SendStatus::Queued);

        Event echo = admission;
        echo.tags.clear();
        echo.id = "status-canonical";
        echo.timestamp = 1770000000;
        app.reduce(echo);
        assert(room.messages.size() == 1 && room.messages.front().id == echo.id &&
               !room.messages.front().pending &&
               room.messages.front().sendStatus == SendStatus::Confirmed);
        app.reduce(sent);
        assert(room.messages.size() == 1 && room.messages.front().id == echo.id &&
               room.messages.front().sendStatus == SendStatus::Confirmed);

        // Own server history can confirm by exact label or exact ID.
        admission.label = "history-status-label";
        admission.text = "same history text";
        app.reduce(admission);
        const string historyLocalId = room.messages.back().id;
        Event history = admission;
        history.tags.clear();
        history.history = true;
        history.id = "unmatched-history-status";
        history.label.clear();
        history.timestamp = 1770000001;
        history.time = "2026-02-02T02:40:01.000Z";
        completeOwnedHistory(app, room, history, "history-owner-unmatched");
        assert(room.messages.size() == 3 && room.messages[1].id == historyLocalId &&
               room.messages[1].sendStatus == SendStatus::Queued &&
               room.messages.back().sendStatus == SendStatus::Confirmed);
        history.id = "matched-history-status";
        history.label = admission.label;
        completeOwnedHistory(app, room, history, "history-owner-matched");
        assert(room.messages.size() == 3 && room.messages[1].id == history.id &&
               room.messages[1].sendStatus == SendStatus::Confirmed);
        const auto assertReopenedOwnHistoryOrder = [&](const vector<string> &expected) {
            Storage reopened;
            const auto durable = reopened.history(room.id, -1);
            assertHistoryIds(durable, expected);
            assert(!reopened.message(room.id, "status-canonical"));
            assert(room.messages.size() == expected.size() + 1);
            for (size_t i = 0; i < expected.size(); ++i) {
                const auto &native = room.messages[i + 1];
                const auto &stored = durable[i];
                assert(native.id == expected[i] && stored.id == native.id &&
                       stored.time == native.time && stored.timestamp == native.timestamp &&
                       stored.orderingTimestamp == native.orderingTimestamp &&
                       stored.label == native.label && stored.text == native.text &&
                       stored.storageSequence == native.storageSequence &&
                       stored.historyOrder == native.historyOrder &&
                       stored.sendStatus == SendStatus::Confirmed &&
                       native.sendStatus == SendStatus::Confirmed && stored.own && native.own);
            }
        };
        assertReopenedOwnHistoryOrder({"matched-history-status", "unmatched-history-status"});
        sent.label = admission.label;
        app.reduce(sent);
        assert(room.messages[1].sendStatus == SendStatus::Confirmed);
        admission.label = "history-status-id";
        app.reduce(admission);
        const auto exactIdPending =
            std::find_if(room.messages.begin(), room.messages.end(),
                         [&](const auto &m) { return m.label == admission.label; });
        assert(exactIdPending != room.messages.end() && exactIdPending->id.starts_with("local:"));
        history.id = exactIdPending->id;
        history.label = "history-request-label";
        completeOwnedHistory(app, room, history, "history-owner-exact-id");
        const auto *exactIdConfirmed = sourceMessage(app.model, room.id, history.id);
        assert(room.messages.size() == 4 && exactIdConfirmed &&
               exactIdConfirmed->id == history.id && exactIdConfirmed->label == admission.label &&
               exactIdConfirmed->sendStatus == SendStatus::Confirmed);
        assertReopenedOwnHistoryOrder(
            {"matched-history-status", "unmatched-history-status", history.id});
        // A stale explicit owner must not fall back to a child's valid send label.
        admission.label = "still-queued-after-stale-owner";
        app.reduce(admission);
        const auto stalePending =
            std::find_if(room.messages.begin(), room.messages.end(),
                         [&](const auto &m) { return m.label == admission.label; });
        assert(stalePending != room.messages.end());
        const string stalePendingId = stalePending->id;
        const auto staleCount = room.messages.size();
        Event stale = history;
        stale.label = admission.label;
        stale.id = "stale-history-must-not-confirm";
        stale.tags["history-owner"] = "retired-history-owner";
        app.reduce(stale);
        const auto *stillQueued = sourceMessage(app.model, room.id, stalePendingId);
        assert(room.messages.size() == staleCount && stillQueued &&
               stillQueued->id == stalePendingId && stillQueued->sendStatus == SendStatus::Queued &&
               !app.storage_.message(room.id, stale.id));

        admission.label = "failed-status-label";
        admission.text = "failed submission";
        app.reduce(admission);
        room.draft = "newer draft";
        Event failure;
        failure.type = "error";
        failure.server = room.server;
        failure.target = room.target;
        failure.label = admission.label;
        failure.text = "Cannot send to channel";
        failure.tags = {{"send-failed", "1"}, {"original-text", admission.text}};
        app.reduce(failure);
        const string recoveredDraft = admission.text + "\nnewer draft";
        assert(room.draft == recoveredDraft);
        assert(std::none_of(room.messages.begin(), room.messages.end(),
                            [&](const auto &m) { return m.label == failure.label; }));
        // A later submission must not inherit completion of the failed label.
        admission.label = "replacement-status-label";
        app.reduce(admission);
        const auto afterFailureCount = room.messages.size();
        sent.label = failure.label;
        app.reduce(sent);
        const auto replacement =
            std::find_if(room.messages.begin(), room.messages.end(),
                         [&](const auto &m) { return m.label == admission.label; });
        assert(room.messages.size() == afterFailureCount && room.draft == recoveredDraft &&
               replacement != room.messages.end() && replacement->label == admission.label &&
               replacement->sendStatus == SendStatus::Queued);

        Event incoming = echo;
        incoming.own = false;
        incoming.nick = "Other";
        incoming.id = "incoming-status";
        incoming.label.clear();
        app.reduce(incoming);
        const auto *incomingRow = sourceMessage(app.model, room.id, incoming.id);
        assert(incomingRow && incomingRow->id == incoming.id &&
               incomingRow->sendStatus == SendStatus::None);
        app.clear(&room);
        sent.label = admission.label;
        app.reduce(sent);
        assert(room.messages.empty());

        // Disconnect must recover an unwritten ghost even after its timer expired.
        assert(!other.messages.front().pending &&
               other.messages.front().sendStatus == SendStatus::Queued);
        other.draft = "newer disconnected draft";
        Event disconnected;
        disconnected.type = "state";
        disconnected.server = other.server;
        disconnected.text = "Disconnected";
        app.reduce(disconnected);
        // One failure yields one system feedback row; a late completion must
        // neither duplicate feedback nor resurrect the removed own ghost.
        assert(other.messages.size() == 1 && !other.messages.front().own &&
               other.messages.front().presence &&
               other.messages.front().sendStatus == SendStatus::None &&
               other.messages.front().activity == ActivityKind::None &&
               other.draft == otherAdmission.text + "\nnewer disconnected draft");
        sent.server = other.server;
        sent.label = otherAdmission.label;
        app.reduce(sent);
        assert(other.messages.size() == 1 && !other.messages.front().own &&
               other.messages.front().presence &&
               other.messages.front().sendStatus == SendStatus::None &&
               other.messages.front().activity == ActivityKind::None &&
               other.draft == otherAdmission.text + "\nnewer disconnected draft");

        app.model.activeBuffer = room.id;
        app.model.effects.clear();
        Event first = admission;
        first.text = "first part";
        first.label = "multipart-cue";
        first.tags = {{"pending", "1"}, {"submission", first.label}};
        Event second = first;
        second.text = "second part";
        second.label += ".part1";
        second.tags["submission-complete"] = "1";
        second.tags["submission-parts"] = "2";
        app.reduce(first);
        app.reduce(second);
        assert(room.messages.size() == 2 && app.model.effects.size() == 1 &&
               app.model.effects.front().type == "send" && !app.model.effects.front().silent &&
               app.model.effects.front().id == room.messages.front().id);
        first.tags.clear();
        first.id = "multipart-cue-first";
        second.tags.clear();
        second.id = "multipart-cue-second";
        app.reduce(first);
        app.reduce(second);
        assert(room.messages.size() == 2 && room.messages.front().id == first.id &&
               room.messages.back().id == second.id &&
               room.messages.back().sendStatus == SendStatus::Confirmed &&
               app.model.effects.size() == 1);
        Event fromOtherClient = first;
        fromOtherClient.label.clear();
        fromOtherClient.id = "other-client-cue";
        fromOtherClient.text = "sent from another client";
        app.reduce(fromOtherClient);
        assert(app.model.effects.size() == 2 && app.model.effects.back().type == "message");
    }
    static void metadataStartup() {
        RenameDrainPeer peer;
        peer.context = "metadataStartup";
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        app.model.settings.retentionDays = 0;
        Identity identity;
        identity.nick = "Me";
        ServerConfig server;
        server.name = "metadata-startup";
        server.host = "127.0.0.1";
        server.port = peer.port;
        server.tls = false;
        app.model.identities = {identity};
        app.model.servers = {server};
        app.clients_[server.name] = std::make_unique<NetworkClient>(server, identity);
        auto &client = *app.clients_.at(server.name);
        const auto drain = [&] {
            peer.fence();
            for (const auto &event : client.poll())
                app.reduce(event);
        };

        client.start();
        peer.accept();
        peer.expect("CAP", {"LS", "302"});
        peer.send(":server CAP * LS "
                  ":batch draft/metadata-2=before-connect,max-keys=0,max-value-bytes=1");
        peer.expect("NICK", {identity.nick});
        peer.expect("USER", {identity.username, "0", "*", identity.realname});
        peer.expect("CAP", {"REQ", "batch draft/metadata-2"});
        peer.send(":server CAP Me ACK :batch draft/metadata-2");
        peer.expect("CAP", {"END"});
        peer.send(":server 001 Me :Welcome\r\n:server 376 Me :End of MOTD");
        peer.expect("METADATA", {"*", "SUB", "avatar", "display-name", "color", "timezone"});
        drain();
        assert(app.model.networks.at(server.name).state == "Ready");

        const auto status = app.model.status;
        peer.send(":server FAIL METADATA KEY_INVALID avatar :Invalid key");
        drain();
        assert(app.model.status == status);
        const auto &log = app.model.buffers.at(server.name + "/*server*").messages;
        assert(std::any_of(log.begin(), log.end(), [](const auto &message) {
            return message.nick == "server" && message.text == "Invalid key";
        }));

        peer.send(":Me!user@localhost JOIN #room");
        peer.expect("WHO", {"#room"});
        drain();
        assert(app.model.buffers.at(server.name + "/#room").joined);
        assert(app.model.status == status);

        peer.send(":server FAIL METADATA KEY_INVALID display-name :Unrelated failure");
        drain();
        assert(app.model.status == "Unrelated failure");
    }
    static void userProfiles() {
        RenameDrainPeer peer;
        peer.context = "userProfiles";
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        Identity identity;
        identity.nick = "Me";
        ServerConfig server;
        server.name = "user-profiles";
        server.host = "127.0.0.1";
        server.port = peer.port;
        server.tls = false;
        server.profile = {{"display-name", "My profile"}};
        app.model.identities = {identity};
        app.model.servers = {server};
        app.rememberProfilePublication();
        app.connect(server.name);
        auto &client = *app.clients_.at(server.name);
        const auto drain = [&] {
            peer.fence();
            for (const auto &event : client.poll())
                app.reduce(event);
            app.updatePeers();
        };
        peer.accept();
        peer.expect("CAP", {"LS", "302"});
        peer.send(":server CAP * LS :batch draft/metadata-2=max-subs=2");
        peer.expect("NICK", {identity.nick});
        peer.expect("USER", {identity.username, "0", "*", identity.realname});
        peer.expect("CAP", {"REQ", "batch draft/metadata-2"});
        peer.send(":server CAP Me ACK :batch draft/metadata-2");
        peer.expect("CAP", {"END"});
        peer.send(":server 001 Me :Welcome\r\n:server 005 Me CASEMAPPING=rfc1459 MONITOR=1 :Support");
        peer.expect("METADATA", {"*", "SUB", "avatar", "display-name"});
        drain();
        peer.fence(); // Drafts without consent must not leave the client.

        auto &settings = app.model.servers.front();
        const string scope = profilePublicationScope(app.model, settings);
        ++settings.port;
        settings.profileConsent = profilePublicationScope(app.model, settings);
        app.rememberProfilePublication();
        drain();
        peer.fence(); // Consent for a changed endpoint must not reach the live one.
        --settings.port;
        settings.profileConsent = scope;
        app.rememberProfilePublication();
        app.updatePeers();
        peer.expect("METADATA", {"*", "SET", "display-name", "My profile"});
        settings.profile["display-name"].clear();
        app.rememberProfilePublication();
        app.updatePeers();
        peer.expect("METADATA", {"*", "SET", "display-name"});
        settings.profile["display-name"] = "Restored";
        app.rememberProfilePublication();
        app.updatePeers();
        peer.expect("METADATA", {"*", "SET", "display-name", "Restored"});
        settings.profileConsent = "-" + scope;
        app.rememberProfilePublication();
        app.updatePeers();
        peer.expect("METADATA", {"*", "SET", "display-name"});

        auto &query = app.buffer(server.name, "Al[ce");
        auto &unrelated = app.buffer("other-network", "Al[ce");
        app.updatePeers();
        peer.expect("MONITOR", {"+", "Al[ce"});
        peer.expect("METADATA", {"Al[ce", "GET", "avatar", "display-name", "color", "timezone"});
        peer.send(":server 730 * :al{ce!user@host");
        peer.expect("METADATA", {"Al[ce", "GET", "avatar", "display-name", "color", "timezone"});
        peer.send(":server METADATA al{ce display-name * :Alice A.");
        drain();
        assert(query.peerPresence == PeerPresence::Online && query.profileName == "Alice A.");
        assert(unrelated.peerPresence == PeerPresence::Unknown && unrelated.profileName.empty());
        app.command(query, "/whois Al[ce");
        peer.expect("WHOIS", {"Al[ce"});
        peer.send(":server 311 Me al{ce user host * :Alice\r\n"
                  ":server 318 Me al{ce :End of WHOIS");
        drain();
        peer.expect("METADATA", {"Al[ce", "GET", "avatar", "display-name", "color", "timezone"});
        peer.send(":server 761 Me al{ce color * #aa33ff\r\n"
                  ":server METADATA al{ce timezone * Europe/Berlin");
        drain();
        const auto &profile = app.model.whoisProfile;
        assert(profile.records.size() == 1 && profile.metadata.at("color") == "#aa33ff" &&
               profile.metadata.at("timezone") == "Europe/Berlin");
        peer.send(":server METADATA al{ce timezone *");
        drain();
        assert(!profile.metadata.contains("timezone"));
        peer.send(":server 766 Me al{ce display-name :Not set");
        drain();
        assert(query.profileName.empty());
        app.disconnect(server.name);
        assert(query.peerPresence == PeerPresence::Unknown && query.avatarPath.empty() &&
               profile.metadata.empty());
    }

    static void avatars() {
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        app.model.servers.emplace_back().name = "avatars";
        auto &network = app.model.networks["avatars"];
        network.nick = "Me";
        network.state = "Ready";
        network.caps = {"batch", "draft/metadata-2"};
        auto &room = app.buffer("avatars", "#[Room]");
        room.joined = true;
        auto &other = app.buffer("avatars", "#other");
        other.joined = true;
        Event metadata;
        metadata.type = "network";
        metadata.server = "avatars";
        metadata.tags = {{"kind", "metadata"}, {"command", "METADATA"}};
        metadata.params = {"#{ROOM}", "avatar", "*", "https://example.org/avatar/{size}.png"};
        app.reduce(metadata);
        const auto original = room.avatar;
        assert(!original.empty() && room.avatarPath.empty() && other.avatar.empty());
        assert(room.messages.empty());
        const auto buffers = app.model.buffers.size();
        metadata.params[0] = "#unjoined";
        app.reduce(metadata);
        metadata.params[0] = "SomeNick";
        app.reduce(metadata);
        assert(app.model.buffers.size() == buffers);
        metadata.params = {"#[room]", "display-name", "*", "ignored"};
        app.reduce(metadata);
        assert(room.avatar == original);
        metadata.params = {"#[room]", "avatar", "*", "https://example.org/old-history.png"};
        metadata.history = true;
        app.reduce(metadata);
        assert(room.avatar == original);
        metadata.history = false;

        // Completion tokens identify one live buffer/URL, not the recipient of a numeric.
        const auto first = ++app.avatarSequence_;
        app.channelAvatars_[room.id] = {room.avatar, first};
        app.finishAvatar({first, "/trusted-worker-cache/first.png"});
        assert(room.avatarPath == "/trusted-worker-cache/first.png");
        metadata.tags["command"] = "761";
        metadata.target = "Me"; // IRC numeric recipient must never become the channel target.
        metadata.params = {"Me", "#{room}", "avatar", "*", "https://example.org/new.png"};
        app.reduce(metadata);
        assert(room.avatar == metadata.params.back() && room.avatarPath.empty());
        app.finishAvatar({first, "/trusted-worker-cache/stale.png"});
        assert(room.avatarPath.empty() && !app.model.buffers.contains("avatars/me"));

        const auto renamedRequest = ++app.avatarSequence_;
        app.channelAvatars_[room.id] = {room.avatar, renamedRequest};
        const auto oldId = room.id;
        app.renameBuffer(oldId, "#Renamed");
        auto &renamed = app.buffer("avatars", "#renamed");
        assert(!app.model.buffers.contains(oldId));
        assert(app.channelAvatars_.at(renamed.id).request == renamedRequest);
        app.finishAvatar({renamedRequest, "/trusted-worker-cache/renamed.png"});
        assert(renamed.avatarPath == "/trusted-worker-cache/renamed.png");
        app.renameBuffer(renamed.id, "#RENAMED");
        assert(renamed.target == "#RENAMED" && !renamed.avatarPath.empty());

        metadata.tags["command"] = "766";
        metadata.params = {"Me", "#renamed", "other-key", "key not set"};
        app.reduce(metadata);
        assert(!renamed.avatarPath.empty());
        metadata.params[2] = "avatar";
        app.reduce(metadata);
        assert(renamed.avatar.empty() && renamed.avatarPath.empty());
        metadata.tags["command"] = "METADATA";
        metadata.params = {"#renamed", "avatar", "*", original};
        app.reduce(metadata);
        metadata.params.pop_back(); // Notification without Value removes metadata.
        app.reduce(metadata);
        assert(renamed.avatar.empty());
        metadata.params.push_back(original);
        app.reduce(metadata);
        metadata.params.back().clear(); // Empty URL is a set-but-unusable avatar.
        app.reduce(metadata);
        assert(renamed.avatar.empty() && renamed.avatarPath.empty());

        metadata.params.back() = original;
        app.reduce(metadata);
        const auto disabledRequest = ++app.avatarSequence_;
        app.channelAvatars_[renamed.id] = {renamed.avatar, disabledRequest};
        renamed.avatarPath = "/trusted-worker-cache/before-disable.png";
        app.model.settings.avatars = false;
        app.finishAvatar({disabledRequest, "/trusted-worker-cache/disabled.png"});
        app.updateAvatars();
        assert(renamed.avatar == original && renamed.avatarPath.empty() &&
               app.channelAvatars_.empty());
        metadata.params.back() = "file:///etc/passwd";
        app.reduce(metadata);
        app.model.settings.avatars = true;
        app.updateAvatars();
        const auto attempted = app.avatarSequence_;
        assert(renamed.avatarPath.empty() && app.channelAvatars_.at(renamed.id).request == 0);
        app.updateAvatars();
        assert(app.avatarSequence_ == attempted); // Failed/invalid metadata is not retried.

        // A joined source owns metadata when RENAME merges an offline destination.
        metadata.params.back() = original;
        app.reduce(metadata);
        const auto mergeRequest = ++app.avatarSequence_;
        app.channelAvatars_[renamed.id] = {renamed.avatar, mergeRequest};
        auto &offline = app.buffer("avatars", "#destination");
        offline.avatar = "https://example.org/obsolete.png";
        offline.avatarPath = "/trusted-worker-cache/obsolete.png";
        app.renameBuffer(renamed.id, offline.target);
        assert(offline.joined && offline.avatar == original && offline.avatarPath.empty());
        app.finishAvatar({mergeRequest, "/trusted-worker-cache/merged.png"});
        assert(offline.avatarPath == "/trusted-worker-cache/merged.png");
        Event part;
        part.type = "part";
        part.server = "avatars";
        part.target = offline.target;
        part.nick = "Me";
        app.reduce(part);
        assert(!offline.joined && offline.avatar.empty() && offline.avatarPath.empty());
        metadata.params = {offline.target, "avatar", "*", original};
        app.reduce(metadata);
        assert(offline.avatar.empty()); // Unjoined channels cannot trigger remote loading.
        offline.joined = true;
        app.reduce(metadata);
        Event caps;
        caps.type = "caps";
        caps.server = "avatars";
        const auto batchLostRequest = ++app.avatarSequence_;
        app.channelAvatars_[offline.id] = {offline.avatar, batchLostRequest};
        offline.avatarPath = "/trusted-worker-cache/before-batch-loss.png";
        caps.params = {"draft/metadata-2"};
        app.reduce(caps);
        assert(offline.avatar.empty() && offline.avatarPath.empty());
        app.reduce(metadata);
        assert(offline.avatar.empty()); // Metadata without its batch dependency is ignored.
        app.finishAvatar({batchLostRequest, "/trusted-worker-cache/after-batch-loss.png"});
        assert(offline.avatarPath.empty());
        offline.avatar = original;
        app.channelAvatars_[offline.id] = {offline.avatar, ++app.avatarSequence_};
        app.finishAvatar({app.channelAvatars_.at(offline.id).request,
                          "/trusted-worker-cache/missing-batch.png"});
        assert(offline.avatarPath.empty());
        app.updateAvatars();
        assert(offline.avatarPath.empty() && !app.channelAvatars_.contains(offline.id));
        caps.params = {"batch", "draft/metadata-2"};
        app.reduce(caps);
        app.reduce(metadata);
        caps.params = {"batch"};
        app.reduce(caps);
        assert(offline.avatar.empty() && offline.avatarPath.empty());
        app.reduce(metadata);
        assert(offline.avatar.empty()); // An unnegotiated metadata message is ignored.
        caps.params.push_back("draft/metadata-2");
        app.reduce(caps);
        app.reduce(metadata);
        Event disconnected;
        disconnected.type = "state";
        disconnected.server = "avatars";
        disconnected.text = "Disconnected";
        app.reduce(disconnected);
        assert(!offline.joined && offline.avatar.empty() && offline.avatarPath.empty());

        offline.joined = true;
        app.reduce(metadata);
        const auto closedRequest = ++app.avatarSequence_;
        const auto closedId = offline.id, closedTarget = offline.target;
        app.channelAvatars_[closedId] = {offline.avatar, closedRequest};
        app.action({"close_buffer", closedId, {}, {}});
        auto &reopened = app.buffer("avatars", closedTarget);
        reopened.joined = true;
        app.reduce(metadata);
        app.finishAvatar({closedRequest, "/trusted-worker-cache/closed.png"});
        assert(reopened.avatar == original && reopened.avatarPath.empty());
    }
    static void messageRevisions() {
        RenameDrainPeer peer;
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        app.messageCount_ = 0;
        app.model.now = 100;
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings); // Keep fixed fixture timestamps on disk too.
        app.model.settings.typingSend = false;
        Identity identity;
        identity.nick = "Me";
        ServerConfig server;
        server.name = "message-revisions";
        server.host = "127.0.0.1";
        server.port = peer.port;
        server.tls = false;
        app.model.identities = {identity};
        app.model.servers = {server};
        app.clients_[server.name] = std::make_unique<NetworkClient>(server, identity);
        auto &client = *app.clients_.at(server.name);
        client.start();
        peer.accept();
        peer.expect("CAP", {"LS", "302"});
        peer.send(":server CAP * LS :message-tags");
        peer.expect("NICK", {identity.nick});
        peer.expect("USER", {identity.username, "0", "*", identity.realname});
        peer.expect("CAP", {"REQ", "message-tags"});
        peer.send(":server CAP Me ACK :message-tags");
        peer.expect("CAP", {"END"});
        peer.send(":server 001 Me :Welcome");
        peer.send(":server 376 Me :End of MOTD");
        const auto deadline = RenameDrainPeer::Clock::now() + std::chrono::seconds(3);
        while (app.model.networks[server.name].state != "Ready") {
            for (const auto &event : client.poll()) {
                if (event.type == "state" &&
                    (event.text == "Failed" || event.text == "Disconnected"))
                    throw std::runtime_error("Message-revision registration " + event.text);
                app.reduce(event);
            }
            RenameDrainPeer::require(RenameDrainPeer::Clock::now() < deadline,
                                     "Message-revision registration deadline expired");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        app.clear(nullptr);

        auto &source = app.buffer("message-revisions", "#search");
        const auto createdRevision = source.messagesRevision;
        assert(createdRevision > 0);
        Message row;
        const char *texts[] = {"alpha beta", "alpha", "beta", "alpha beta"};
        for (size_t i = 0; i < 4; ++i) {
            row.id = "search-" + std::to_string(i);
            row.text = texts[i];
            app.insert(source, row, false);
        }
        assert(source.messages.size() == 4 && source.messagesRevision == createdRevision);
        app.action({"search", source.id, "alpha", {}});
        auto &results = app.buffer(source.server, "*search*", "search");
        assert(results.messages.size() == 3);
        const auto searchRevision = results.messagesRevision;
        const string searchFirst = results.messages.front().id,
                     searchLast = results.messages.back().id;
        const string searchMiddle = results.messages[1].id;
        // Refresh replaces only the interior identity; count and endpoint cache keys collide.
        assert(results.searchSource == source.id);
        app.action({"search", results.id, "beta", {}});
        assert(results.messages.size() == 3 && results.messages.front().id == searchFirst &&
               results.messages.back().id == searchLast);
        assert(results.messages[1].id == "search:#search:search-2" &&
               results.messages[1].id != searchMiddle && results.messagesRevision > searchRevision);
        const auto sourceRevision = source.messagesRevision;
        app.clear(&source);
        assert(source.messages.empty() && source.messagesRevision > sourceRevision &&
               app.messageCount_ == 0);

        auto &history = app.buffer(server.name, "#history");
        const auto historyCreatedRevision = history.messagesRevision;
        Event playback;
        playback.type = "message";
        playback.server = history.server;
        playback.target = history.target;
        playback.nick = "Other";
        playback.text = "history row";
        playback.history = true;
        playback.id = "history-2";
        playback.timestamp = 2;
        app.reduce(playback);
        playback.id = "history-4";
        playback.timestamp = 4;
        app.reduce(playback);
        assert(history.messages.size() == 2 && history.messages.front().id == "history-2" &&
               history.messages.back().id == "history-4" &&
               history.messagesRevision == historyCreatedRevision);
        playback.id = "history-1";
        playback.timestamp = 1;
        app.reduce(playback);
        assert(history.messages.size() == 3 && history.messages.front().id == "history-1" &&
               history.messages.back().id == "history-4" &&
               history.messagesRevision > historyCreatedRevision);
        const auto prependRevision = history.messagesRevision;
        playback.id = "history-3";
        playback.timestamp = 3;
        app.reduce(playback);
        assert(history.messages.size() == 4 && history.messages.front().id == "history-1" &&
               history.messages.back().id == "history-4" && history.messages[2].id == "history-3" &&
               history.messagesRevision > prependRevision);
        app.clear(&history);

        auto &echoRoom = app.buffer("message-revisions", "EchoPeer", "query");
        row.id = "echo-first";
        row.text = "first";
        row.timestamp = 1;
        app.insert(echoRoom, row, false);
        Event pending;
        pending.type = "message";
        pending.server = echoRoom.server;
        pending.target = echoRoom.target;
        pending.nick = "Me";
        pending.text = "interior pending echo";
        pending.label = "interior-echo-label";
        pending.timestamp = 2;
        pending.own = true;
        pending.tags["pending"] = "1";
        app.reduce(pending);
        row.id = "echo-last";
        row.text = "last";
        row.timestamp = 3;
        app.insert(echoRoom, row, false);
        assert(echoRoom.messages.size() == 3 && echoRoom.messages[1].pending);
        const string pendingId = echoRoom.messages[1].id;
        const string originalLabel = echoRoom.messages[1].label;
        assert(originalLabel == pending.label);
        assert(pendingId.starts_with("local:"));
        const auto labelRevision = echoRoom.messagesRevision;
        assert(app.pending_.contains(echoRoom.id + "\n" + pendingId));
        Event relabeled = pending;
        relabeled.tags.clear();
        relabeled.id = pendingId;
        relabeled.label = "rebound-echo-label";
        app.reduce(relabeled); // Pending-map membership matches by ID, not the changed label.
        assert(echoRoom.messages.size() == 3 && echoRoom.messages.front().id == "echo-first" &&
               echoRoom.messages.back().id == "echo-last" && echoRoom.messages[1].id == pendingId &&
               echoRoom.messages[1].label == relabeled.label &&
               echoRoom.messages[1].label != originalLabel && !echoRoom.messages[1].pending &&
               echoRoom.messagesRevision > labelRevision &&
               !app.pending_.contains(echoRoom.id + "\n" + pendingId));
        const string pendingLabel = echoRoom.messages[1].label;
        const auto echoRevision = echoRoom.messagesRevision;
        Event confirmed = relabeled;
        confirmed.id = "interior-canonical-id";
        app.reduce(confirmed);
        assert(echoRoom.messages.size() == 3 && echoRoom.messages.front().id == "echo-first" &&
               echoRoom.messages.back().id == "echo-last");
        assert(echoRoom.messages[1].id == confirmed.id && confirmed.id != pendingId &&
               !echoRoom.messages[1].pending && echoRoom.messagesRevision > echoRevision);
        const auto &confirmedRow = echoRoom.messages[1];
        assert(confirmedRow.label == pendingLabel); // Canonical label key survives the ID change.
        app.action({"send", echoRoom.id, "reply after confirmation", confirmedRow.id});
        const auto reply = peer.read();
        assert(reply.command == "PRIVMSG" &&
               reply.params == (vector<string>{echoRoom.target, "reply after confirmation"}) &&
               reply.tags.at("+reply") == confirmed.id && reply.tags.at("+reply") != pendingId);
        app.action({"react", echoRoom.id, "+1", confirmedRow.id});
        const auto reaction = peer.read();
        assert(reaction.command == "TAGMSG" && reaction.params == vector<string>{echoRoom.target} &&
               reaction.tags.at("+draft/react") == "+1" &&
               reaction.tags.at("+reply") == confirmed.id &&
               reaction.tags.at("+reply") != pendingId);

        // Rejected Core actions must neither mutate the row nor enqueue a TAGMSG.
        // A subsequent real send is the FIFO witness, avoiding socket-idle timing checks.
        auto rejectedReaction = [&](const string &bufferId, const string &messageId,
                                    bool reconnect = false) {
            const auto reactions = echoRoom.messages[1].reactions;
            const auto revision = echoRoom.messagesRevision;
            app.action({"react", bufferId, "+1", messageId});
            assert(echoRoom.messages[1].reactions == reactions &&
                   echoRoom.messagesRevision == revision);
            if (reconnect)
                app.model.networks.at(server.name).state = "Ready";
            app.action({"send", echoRoom.id, "reaction rejection fence", {}});
            const auto marker = peer.read();
            assert(marker.command == "PRIVMSG" &&
                   marker.params == (vector<string>{echoRoom.target, "reaction rejection fence"}) &&
                   !marker.tags.contains("+draft/react") &&
                   !marker.tags.contains("+draft/unreact"));
        };
        auto &network = app.model.networks.at(server.name);
        const auto negotiatedCaps = network.caps;
        assert(negotiatedCaps.contains("message-tags"));
        network.caps.clear();
        rejectedReaction(echoRoom.id, confirmed.id);
        network.caps = negotiatedCaps;
        for (const auto *deny : {"reply", "draft/react", "*", "*,-draft/react"}) {
            network.clientTagDeny = deny;
            rejectedReaction(echoRoom.id, confirmed.id);
        }
        echoRoom.messages[1].reactions["+1"] = {"mE"};
        for (const auto *deny : {"draft/unreact", "reply", "*,-draft/unreact"}) {
            network.clientTagDeny = deny;
            rejectedReaction(echoRoom.id, confirmed.id);
        }
        network.clientTagDeny.clear();
        echoRoom.messages[1].reactions.clear();
        rejectedReaction(echoRoom.id, "missing-server-id");
        rejectedReaction(echoRoom.id, pendingId); // The superseded local identity is stale.
        auto &diagnostics = app.buffer(server.name, "*server*", "server");
        assert(diagnostics.messages.size() == 1 && diagnostics.messages.front().presence &&
               !diagnostics.messages.front().own);
        // Keep this rejection diagnostic out of the later global two-message retention fixture.
        app.clear(&diagnostics);
        echoRoom.messages[1].deleted = true;
        rejectedReaction(echoRoom.id, confirmed.id);
        echoRoom.messages[1].deleted = false;
        echoRoom.messages[1].pending = true;
        rejectedReaction(echoRoom.id, confirmed.id);
        echoRoom.messages[1].pending = false;
        echoRoom.messages[1].presence = true;
        rejectedReaction(echoRoom.id, confirmed.id);
        echoRoom.messages[1].presence = false;
        rejectedReaction(results.id, results.messages.front().id);

        const auto connectedState = network.state;
        assert(connectedState == "Ready");
        network.state = "Disconnected"; // Retained capabilities do not authorize a send.
        rejectedReaction(echoRoom.id, confirmed.id, true);

        // Reloading an own reaction from disk must select unreact even when the
        // fresh transport has never seen this message/reaction pair.
        const Message canonicalRow = echoRoom.messages[1];
        Message restored = canonicalRow;
        restored.id = "restored-own-reaction";
        restored.reactions["+1"] = {"mE"};
        app.storage_.append(echoRoom.id, restored);
        const auto reloaded = app.storage_.message(echoRoom.id, restored.id);
        RenameDrainPeer::require(reloaded.has_value(), "Restored reaction fixture row is missing");
        echoRoom.messages[1] = *reloaded;
        network.clientTagDeny = "draft/unreact";
        rejectedReaction(echoRoom.id, restored.id);
        network.clientTagDeny = "draft/react";
        app.action({"react", echoRoom.id, "+1", restored.id});
        const auto unreact = peer.read();
        assert(unreact.command == "TAGMSG" && unreact.params == vector<string>{echoRoom.target} &&
               unreact.tags.at("+draft/unreact") == "+1" &&
               unreact.tags.at("+reply") == restored.id && !unreact.tags.contains("+draft/react"));
        network.clientTagDeny.clear();
        echoRoom.messages[1] = canonicalRow;

        // Unknown CASEMAPPING retains RFC1459 identity semantics; ASCII does not.
        // Denying the opposite operation proves Core checks the selected tag.
        const string actualNick = network.nick;
        network.nick = "Me[";
        Event mapping;
        mapping.type = "network";
        mapping.server = server.name;
        for (const bool ascii : {false, true}) {
            mapping.tags = {{"kind", "isupport"},
                            {"CASEMAPPING", ascii ? "ascii" : "unknown-server-mapping"},
                            {"CLIENTTAGDENY", ascii ? "draft/unreact" : "draft/react"}};
            app.reduce(mapping);
            assert(network.caseMapping == (ascii ? "ascii" : "unknown-server-mapping"));
            echoRoom.messages[1] = canonicalRow;
            echoRoom.messages[1].id = ascii ? "ascii-own-reaction" : "unknown-own-reaction";
            echoRoom.messages[1].reactions["+1"] = {"Me{"};
            const string messageId = echoRoom.messages[1].id;
            app.action({"react", echoRoom.id, "+1", messageId});
            const auto selectedReaction = peer.read();
            assert(selectedReaction.command == "TAGMSG" &&
                   selectedReaction.params == vector<string>{echoRoom.target} &&
                   selectedReaction.tags.at("+reply") == messageId &&
                   selectedReaction.tags.at(ascii ? "+draft/react" : "+draft/unreact") == "+1" &&
                   !selectedReaction.tags.contains(ascii ? "+draft/unreact" : "+draft/react"));
        }
        mapping.tags = {{"kind", "isupport"}};
        app.reduce(mapping);
        network.nick = actualNick;
        echoRoom.messages[1] = canonicalRow;

        const auto trimRevision = echoRoom.messagesRevision;
        app.model.settings.maxMessages = 2;
        app.trim();
        assert(echoRoom.messages.size() == 2 && echoRoom.messages.front().id == confirmed.id &&
               echoRoom.messages.back().id == "echo-last" &&
               echoRoom.messagesRevision > trimRevision && app.messageCount_ == 2);
        const auto clearRevision = echoRoom.messagesRevision;
        app.clear(&echoRoom);
        assert(echoRoom.messages.empty() && echoRoom.messagesRevision > clearRevision);
        const string closedId = echoRoom.id, closedTarget = echoRoom.target;
        const auto closedRevision = echoRoom.messagesRevision;
        app.action({"close_buffer", closedId, {}, {}});
        assert(!app.model.buffers.contains(closedId));
        auto &reopened = app.buffer("message-revisions", closedTarget, "query");
        assert(reopened.id == closedId && reopened.messages.empty() &&
               reopened.messagesRevision > closedRevision);

        auto &mergeSource = app.buffer("message-revisions", "#old");
        auto &destination = app.buffer("message-revisions", "#new");
        const int64_t timestamps[] = {1, 0, 2, 4};
        for (size_t i = 0; i < 4; ++i) {
            row.id = "merge-" + std::to_string(i);
            row.timestamp = timestamps[i];
            app.insert(destination, row, false);
        }
        row.id = "merge-1";
        row.timestamp = 3;
        app.insert(mergeSource, row, false);
        const string oldId = mergeSource.id;
        const auto mergeSourceRevision = mergeSource.messagesRevision;
        const auto destinationRevision = destination.messagesRevision;
        assert(destination.messages[1].id == "merge-1" && destination.messages[2].id == "merge-2");
        // A duplicate gains its missing timestamp, reordering only the destination's interior.
        app.renameBuffer(oldId, destination.target);
        assert(!app.model.buffers.contains(oldId) && destination.messages.size() == 4 &&
               destination.messages.front().id == "merge-0" &&
               destination.messages.back().id == "merge-3");
        assert(destination.messages[1].id == "merge-2" && destination.messages[2].id == "merge-1" &&
               destination.messages[2].timestamp == 3 &&
               destination.messagesRevision > destinationRevision &&
               destination.messagesRevision > mergeSourceRevision);
    }
    static void renameDuringDisconnect(bool disconnectCommand) {
        RenameDrainPeer peer;
        Application app; // Stop/join the real worker before closing the peer, including on failure.
        app.model = Model{};
        app.savingAllowed_ = false;
        Identity identity;
        identity.nick = "Me";
        ServerConfig server;
        server.name = disconnectCommand ? "rename-drain-command" : "rename-drain-action";
        server.host = "127.0.0.1";
        server.port = peer.port;
        server.tls = false;
        app.model.identities = {identity};
        app.model.servers = {server};
        app.clients_[server.name] = std::make_unique<NetworkClient>(server, identity);
        auto &client = *app.clients_.at(server.name);
        client.start();
        peer.accept();
        peer.expect("CAP", {"LS", "302"});
        peer.send(":server CAP * LS :");
        peer.expect("NICK", {identity.nick});
        peer.expect("USER", {identity.username, "0", "*", identity.realname});
        peer.expect("CAP", {"END"});
        peer.send(":server 001 Me :Welcome");
        peer.send(":server 376 Me :End of MOTD");
        const auto deadline = RenameDrainPeer::Clock::now() + std::chrono::seconds(3);
        while (app.model.networks[server.name].state != "Ready") {
            for (const auto &event : client.poll()) {
                if (event.type == "state" &&
                    (event.text == "Failed" || event.text == "Disconnected")) {
                    const auto error = event.tags.find("error");
                    throw std::runtime_error(
                        "Rename-drain registration " + event.text +
                        (error == event.tags.end() ? "" : ": " + error->second));
                }
                app.reduce(event);
            }
            RenameDrainPeer::require(RenameDrainPeer::Clock::now() < deadline,
                                     "Rename-drain registration deadline expired");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        peer.send(":Me!user@localhost JOIN #old");
        peer.expect("WHO", {"#old"}); // Own JOIN queries membership before the PING response.
        peer.fence();
        for (const auto &event : client.poll())
            app.reduce(event);
        const string oldId = server.name + "/#old", newId = server.name + "/#new";
        auto &source = app.model.buffers.at(oldId);
        assert(source.joined);
        const string original = "  queued draft 猫✨\nsecond line\t  ";
        source.draft = original;
        app.model.actions = {{disconnectCommand ? "command" : "disconnect",
                              oldId,
                              disconnectCommand ? "/disconnect" : server.name,
                              {}},
                             {"send", oldId, source.draft, {}}};
        source.draft.clear(); // Composer transfers the submission to the queued action.
        bool renamed = false;
        app.model.bufferRenamed = [&](const string &from, const string &to) {
            assert(!renamed && from == oldId && to == newId);
            assert(app.model.actions.empty()); // The remaining send is already in the active batch.
            assert(!app.model.buffers.contains(oldId));
            assert(app.model.buffers.at(newId).draft.empty());
            renamed = true;
        };
        peer.send(":Operator!user@localhost RENAME #old #new :Moved during disconnect");
        peer.fence(); // Real PONG proves RENAME was queued; do not poll it before dispatch.
        assert(!renamed && app.model.buffers.contains(oldId) &&
               !app.model.buffers.contains(newId) && source.draft.empty());

        // Bypass only tick's initial poll: disconnect must stop/drain RENAME inside this batch.
        app.dispatchActions();
        assert(renamed && !app.model.buffers.contains(oldId));
        const auto &destination = app.model.buffers.at(newId);
        assert(destination.target == "#new" && destination.draft == original);
        assert(app.model.networks.at(server.name).state == "Disconnected" && !destination.joined);
        assert(app.model.status ==
               "Not connected to " + server.name); // Not a closed-buffer rejection.
        assert(app.model.actions.empty() && app.queuedSends_.empty() && app.pending_.empty());
        app.model.bufferRenamed = {};
    }
    static void presenceInheritance() {
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        app.model.settings.retentionDays = 0;
        app.model.networks["presence-a"].nick = "Me";
        app.model.networks["presence-b"].nick = "Me";
        auto &a = app.buffer("presence-a", "#chan");
        auto &b = app.buffer("presence-b", "#chan");
        app.model.settings.channelPresence["#chan"] = PresenceMode::Hidden;
        app.model.settings.channelPresence[a.id] = PresenceMode::Global;
        int sequence = 0;
        auto join = [&](Buffer &room, size_t expectedRows) {
            Event event;
            event.type = "join";
            event.server = room.server;
            event.target = room.target;
            event.id = "presence-inheritance-" + std::to_string(++sequence);
            event.nick = "Quiet" + std::to_string(sequence);
            event.timestamp = 1770000000 + sequence;
            app.reduce(event);
            assert(room.messages.size() == expectedRows);
            assert(std::any_of(room.nicks.begin(), room.nicks.end(),
                               [&](const auto &nick) { return nick.name == event.nick; }));
            if (!room.messages.empty() && room.messages.back().id == event.id)
                assert(room.messages.back().presence &&
                       room.messages.back().activity == ActivityKind::Join);
        };
        // An explicit ID-level Global bypasses the shared target override;
        // the same target on another network still inherits Hidden.
        app.model.settings.presence = PresenceMode::All;
        join(a, 1);
        join(b, 0);
        app.model.settings.presence = PresenceMode::Hidden;
        join(a, 1);
        join(b, 0);
        app.model.settings.presence = PresenceMode::Smart;
        join(a, 2); // Smart keeps truthful raw activity even for a quiet newcomer.
        join(b, 0);
        app.model.settings.presence = PresenceMode::All;
        join(a, 3); // Global remains inherited after future preference changes.
        join(b, 0);
        // Concrete ID overrides win too, independently of global and target.
        app.model.settings.channelPresence[b.id] = PresenceMode::All;
        join(b, 1);
        app.model.settings.channelPresence[b.id] = PresenceMode::Smart;
        join(b, 2);
        app.model.settings.channelPresence[b.id] = PresenceMode::Hidden;
        join(b, 2);
        app.model.settings.channelPresence.erase(b.id);
        join(b, 2); // Removing an ID reveals the still-shared Hidden override.
        app.model.settings.channelPresence.erase("#chan");
        join(b, 3); // Without either override the global All setting applies.
    }
    static void sidebarPreferences() {
        Application app;
        app.model = Model{};
        app.model.servers = {ServerConfig{.name = "one"}, ServerConfig{.name = "two"}};
        auto &room = app.buffer("one", "#same");
        auto &peer = app.buffer("two", "#same");
        auto &target = app.buffer("one", "#destination");
        const auto roomId = room.id, peerId = peer.id, targetId = target.id;
        room.lastChatTimestamp = 20;
        peer.lastChatTimestamp = 10;
        peer.draft = "An unsent cross-network draft";
        const auto &settings = app.model.settings.sidebar;

        app.action({"sidebar-hide-muted", "two", "on", {}});
        app.action({"sidebar-manual-order", {}, "on", {}});
        app.action({"sidebar-move-network", "two", "one", {}});
        app.action({"sidebar-move-chat", targetId, roomId, {}});
        assert((settings.networks == vector<string>{"two", "one"}));
        assert((settings.conversations == vector<string>{targetId, roomId, peerId}));

        app.action({"sidebar-category-create", roomId, "Shared", {}});
        const auto shared = settings.membership.at(roomId);
        app.action({"sidebar-category-select", peerId, shared, {}});
        app.action({"sidebar-category-create", targetId, " Destination ", {}});
        const auto destination = settings.membership.at(targetId);
        app.action({"sidebar-category-create", {}, "shared", {}});
        assert(settings.categories.size() == 2);
        app.action({"sidebar-category-rename", shared, "Destination", {}});
        assert(settings.category(shared)->name == "Shared");
        app.action({"sidebar-category-rename", shared, "Renamed", {}});
        app.action({"sidebar-category-move", destination, shared, {}});
        app.action({"sidebar-category-fold", shared, {}, {}});
        assert(settings.categories.front().id == destination &&
               settings.category(shared)->name == "Renamed" && settings.category(shared)->collapsed);

        app.renameBuffer(roomId, "#renamed");
        const string renamed = "one/#renamed";
        assert(!settings.membership.contains(roomId) && settings.membership.at(renamed) == shared);
        assert((settings.conversations == vector<string>{targetId, renamed, peerId}));
        app.renameBuffer(renamed, "#destination");
        assert((settings.conversations == vector<string>{targetId, peerId}));
        assert(settings.membership.at(targetId) == destination &&
               settings.membership.at(peerId) == shared && !settings.membership.contains(renamed));

        Model restored;
        app.storage_.load(restored);
        assert(restored.settings.sidebar == settings && settings.hideMuted == set<string>{"two"});
        app.action({"sidebar-category-delete", shared, {}, {}});
        assert(!settings.membership.contains(peerId) && settings.membership.contains(targetId));
        assert(app.model.buffers.at(peerId).draft == "An unsent cross-network draft");
        app.storage_.load(restored);
        assert(restored.settings.sidebar == settings && settings.categories.size() == 1);
    }

    static void chatActivityPins() {
        Application app;
        app.model = Model{};
        app.messageCount_ = 0;
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings); // Keep fixed fixture timestamps on disk too.
        app.storage_.saveSettings(
            app.model.settings); // Restart must use the same retention policy.
        app.model.networks["chat-order"].nick = "Me";
        auto &room = app.buffer("chat-order", "#room");
        auto &query = app.buffer(room.server, "Friend", "query");
        auto &utility = app.buffer(room.server, "*server*", "server");
        Event chat;
        chat.type = "message";
        chat.server = room.server;
        chat.target = room.target;
        chat.nick = "Speaker";
        chat.text = "actual chat";
        chat.id = "shared-source-id";
        chat.timestamp = 1700000000;
        chat.time = "2023-11-14T22:13:20.100000001Z";
        app.reduce(chat);
        assert(room.lastChatTimestamp == chat.timestamp && room.lastChatSequence > 0);
        assert(room.messages.back().liveChat);
        const auto firstSequence = room.lastChatSequence;
        chat.target = query.target;
        chat.time = "2023-11-14T23:13:20.100000001+01:00";
        chat.type = "action";
        chat.nick = "Me";
        chat.own = true;
        app.reduce(chat);
        assert(chatActivityBefore(query, room) && query.messages.back().action &&
               query.messages.back().own);
        const auto storedRoom = app.storage_.message(room.id, chat.id);
        const auto storedQuery = app.storage_.message(query.id, chat.id);
        assert(storedRoom && storedRoom->storageSequence == firstSequence);
        assert(!storedRoom->liveChat && !query.messages.back().liveChat);
        assert(storedQuery && storedQuery->action &&
               storedQuery->storageSequence == query.lastChatSequence &&
               storedQuery->storageSequence > firstSequence);
        const auto latest = query.lastChatSequence;
        // Equal instants (including offset spellings) retain durable tie order on restart.
        {
            Storage restarted;
            Model reloaded;
            restarted.load(reloaded);
            const auto &reloadedRoom = reloaded.buffers.at(room.id);
            const auto &reloadedQuery = reloaded.buffers.at(query.id);
            assert(reloadedRoom.lastChatSequence == firstSequence &&
                   reloadedQuery.lastChatSequence == latest &&
                   reloadedRoom.lastChatTimestamp == reloadedQuery.lastChatTimestamp &&
                   chatActivityBefore(reloadedQuery, reloadedRoom));
        }
        // Replay/backfill can carry later server times but never promote a live chat.
        chat.id = "future-history";
        chat.history = true;
        chat.timestamp += 100;
        app.reduce(chat);
        assert(query.lastChatSequence == latest &&
               query.lastChatTimestamp == room.lastChatTimestamp);
        chat.history = false;
        chat.own = false;
        chat.type = "typing";
        chat.id = "typing-does-not-count";
        app.reduce(chat);
        assert(query.lastChatSequence == latest);
        Message presence;
        presence.id = "presence-does-not-count";
        presence.presence = true;
        presence.timestamp = chat.timestamp + 100;
        assert(app.insert(query, presence));
        assert(query.lastChatSequence == latest);
        chat.type = "message";
        chat.id = "server-does-not-count";
        chat.target = "*server*";
        app.reduce(chat);
        assert(utility.lastChatTimestamp == 0);
        // A repeated durable ID outside the deque is still not a new chat.
        room.messages.clear();
        chat.target = room.target;
        chat.id = "shared-source-id";
        app.reduce(chat);
        assert(room.lastChatSequence == firstSequence && room.lastChatTimestamp == 1700000000);
        assert(!room.messages.back().liveChat);
        const auto replayedRoom = app.storage_.message(room.id, chat.id);
        assert(replayedRoom && replayedRoom->storageSequence == firstSequence);
        room.archived = true;
        app.action({"pin_buffer", room.id, "on", {}});
        app.action({"pin_buffer", query.id, "on", {}});
        app.action({"pin_buffer", room.id, "on", {}});
        const vector<string> pins{query.id, room.id};
        assert(app.model.settings.pinnedBuffers == pins && room.archived);
        app.action({"pin_buffer", "", "on", {}});
        app.action({"pin_buffer", utility.id, "on", {}});
        app.action({"pin_buffer", room.id, "toggle", {}});
        assert(app.model.settings.pinnedBuffers == pins);
        Model restored;
        app.storage_.load(restored);
        assert(restored.settings.pinnedBuffers == pins);
        app.action({"pin_buffer", query.id, "off", {}});
        assert(app.model.settings.pinnedBuffers == vector<string>{room.id} &&
               chatActivityBefore(query, room));
        app.action({"pin_buffer", query.id, "on", {}});
        const string oldId = room.id;
        app.model.settings.channelPresence[oldId] = PresenceMode::Hidden;
        app.model.settings.bufferFools[oldId] = false;
        app.renameBuffer(oldId, "#renamed");
        const string renamed = "chat-order/#renamed";
        assert((app.model.settings.pinnedBuffers == vector<string>{query.id, renamed}));
        assert(app.model.settings.channelPresence.at(renamed) == PresenceMode::Hidden &&
               !app.model.settings.bufferFools.at(renamed));
        app.storage_.load(restored);
        assert(restored.settings.pinnedBuffers == app.model.settings.pinnedBuffers);
        app.renameBuffer(renamed, query.target);
        assert(app.model.settings.pinnedBuffers == vector<string>{query.id} &&
               query.lastChatSequence == latest);
        app.storage_.load(restored);
        assert(restored.settings.pinnedBuffers == vector<string>{query.id});
        const string closed = query.id, target = query.target;
        app.action({"close_buffer", closed, {}, {}});
        app.storage_.load(restored);
        assert(restored.settings.pinnedBuffers.empty() && !restored.buffers.contains(closed));
        auto &reopened = app.buffer("chat-order", target, "query");
        assert(app.model.settings.pinnedBuffers.empty() && reopened.lastChatTimestamp > 0);
        assert(app.model.settings.channelPresence.at(closed) == PresenceMode::Hidden &&
               !app.model.settings.bufferFools.at(closed));
        app.action({"close_buffer", closed, {}, {}});
        app.action({"source-jump", closed, "shared-source-id", {}});
        assert(app.model.buffers.at(closed).lastChatTimestamp == 1700000100 &&
               app.model.settings.pinnedBuffers.empty());

        auto &destination = app.buffer("chat-order", "#duplicate-destination");
        auto &middle = app.buffer("chat-order", "#duplicate-middle");
        auto &source = app.buffer("chat-order", "#duplicate-source");
        Message duplicate;
        duplicate.id = "merge-duplicate";
        duplicate.nick = "Speaker";
        duplicate.text = "same message";
        duplicate.timestamp = 1700000200;
        assert(app.insert(destination, duplicate));
        duplicate.id = "middle-row";
        assert(app.insert(middle, duplicate));
        duplicate.id = "merge-duplicate";
        assert(app.insert(source, duplicate));
        const auto survivorSequence = destination.lastChatSequence;
        assert(chatActivityBefore(source, middle) && chatActivityBefore(middle, destination));
        app.renameBuffer(source.id, destination.target);
        assert(destination.lastChatSequence == survivorSequence &&
               chatActivityBefore(middle, destination));

        auto &echoRoom = app.buffer("chat-order", "#echo-correction");
        auto &between = app.buffer("chat-order", "#echo-between");
        Message pending;
        pending.id = "local:corrected-own";
        pending.label = "corrected-own";
        pending.nick = "Me";
        pending.text = "own pending";
        pending.timestamp = 1700000310;
        pending.own = pending.pending = true;
        assert(app.insert(echoRoom, pending));
        Message other;
        other.id = "between-message";
        other.nick = "Speaker";
        other.timestamp = 1700000305;
        assert(app.insert(between, other));
        assert(chatActivityBefore(echoRoom, between));
        Event echo;
        echo.type = "message";
        echo.server = echoRoom.server;
        echo.target = echoRoom.target;
        echo.id = "confirmed-own";
        echo.label = pending.label;
        echo.text = pending.text;
        echo.nick = "Me";
        echo.own = true;
        echo.timestamp = 1700000300;
        app.reduce(echo);
        assert(echoRoom.lastChatTimestamp == echo.timestamp &&
               chatActivityBefore(between, echoRoom));
        other.id = "preceding-real-chat";
        assert(app.insert(echoRoom, other));
        pending.id = "local:second-correction";
        pending.label = "second-correction";
        pending.timestamp = 1700000320;
        assert(app.insert(echoRoom, pending));
        Message laterReplay = other;
        laterReplay.id = "echo-room-future-replay";
        laterReplay.history = true;
        laterReplay.timestamp = 1700001000;
        assert(app.insert(echoRoom, laterReplay));
        echo.id = "confirmed-second-correction";
        echo.label = pending.label;
        echo.timestamp = 1700000290;
        app.reduce(echo);
        assert(echoRoom.lastChatTimestamp == other.timestamp && echoRoom.lastChatId == other.id);

        auto &historyEchoRoom = app.buffer("chat-order", "#history-own-confirmation");
        pending.id = "local:history-own";
        pending.label = "history-own";
        pending.timestamp = 1700000100;
        assert(app.insert(historyEchoRoom, pending));
        echo.target = historyEchoRoom.target;
        echo.id = "history-confirmed-own";
        echo.label = pending.label;
        echo.history = true;
        echo.timestamp = 1700000200;
        completeOwnedHistory(app, historyEchoRoom, echo, "chat-activity-history-confirmation");
        assert(historyEchoRoom.lastChatTimestamp == pending.timestamp &&
               historyEchoRoom.messages.back().timestamp == echo.timestamp);
        app.renameBuffer(historyEchoRoom.id, "#history-own-renamed");
        auto &historyRenamed = app.buffer("chat-order", "#history-own-renamed");
        assert(historyRenamed.lastChatTimestamp == pending.timestamp);
        app.repairChatActivity(historyRenamed);
        assert(historyRenamed.lastChatTimestamp == pending.timestamp);
        echo.target = historyRenamed.target;
        echo.history = false;
        echo.timestamp = 1700000250;
        app.reduce(echo);
        assert(historyRenamed.lastChatTimestamp == echo.timestamp &&
               historyRenamed.replayChatKeys.empty());
        auto &pureHistory = app.buffer("chat-order", "#pure-own-history");
        Message historicalOwn = pending;
        historicalOwn.id = "pure-historical-own";
        historicalOwn.history = true;
        historicalOwn.pending = false;
        assert(app.insert(pureHistory, historicalOwn));
        echo.target = pureHistory.target;
        echo.id = historicalOwn.id;
        echo.label = historicalOwn.label;
        echo.history = true;
        echo.timestamp = 1700000400;
        completeOwnedHistory(app, pureHistory, echo, "chat-activity-historical-own-replay");
        app.renameBuffer(pureHistory.id, "#pure-own-history-renamed");
        assert(app.buffer("chat-order", "#pure-own-history-renamed").lastChatTimestamp == 0);

        // A later-opened destination must not admit the source's earlier replay rows.
        auto &replaySource = app.buffer("chat-order", "#replay-source");
        Message replay = other;
        replay.id = "later-history";
        replay.history = true;
        replay.timestamp = 1700001000;
        assert(app.insert(replaySource, replay));
        auto &seededDestination = app.buffer("chat-order", "#seeded-destination");
        other.id = "seeded-live";
        other.timestamp = 1700000500;
        assert(app.insert(seededDestination, other));
        const string seededId = seededDestination.id, seededTarget = seededDestination.target;
        app.action({"close_buffer", seededId, {}, {}});
        auto &seeded = app.buffer("chat-order", seededTarget);
        assert(seeded.lastChatTimestamp == other.timestamp);
        app.renameBuffer(replaySource.id, seeded.target);
        assert(seeded.lastChatTimestamp == other.timestamp);
        app.repairChatActivity(seeded);
        assert(seeded.lastChatTimestamp == other.timestamp);

        auto &historyDestination = app.buffer("chat-order", "#history-duplicate");
        replay.id = "history-then-live-merge";
        assert(app.insert(historyDestination, replay));
        const auto historicalSequence = historyDestination.messages.back().storageSequence;
        auto &liveSource = app.buffer("chat-order", "#live-duplicate");
        other.id = replay.id;
        assert(app.insert(liveSource, other));
        app.renameBuffer(liveSource.id, historyDestination.target);
        assert(historyDestination.lastChatSequence == historicalSequence &&
               !historyDestination.chatReplaySequences.contains(historicalSequence));
    }
    static void notificationPolicies() {
        Application app;
        app.model = Model{};
        app.messageCount_ = 0;
        app.model.settings.retentionDays = 30;
        const string first = "notification-one", second = "notification-two";
        app.model.networks[first].nick = app.model.networks[second].nick = "MyNick";
        auto &query = app.buffer(first, "Speaker");
        app.model.activeBuffer = query.id;
        Event message;
        message.type = "message";
        message.server = first;
        message.target = "MyNick";
        message.nick = "Speaker";
        message.timestamp = std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch()).count();
        int nextId = 0;
        const auto receive = [&] {
            app.model.effects.clear();
            message.id = "attention-" + std::to_string(++nextId);
            ++message.timestamp;
            app.receive(message);
            return std::ranges::count(app.model.effects, "notify", &Event::type);
        };
        auto &policy = app.model.settings.notifications;
        const auto check = [&](NotificationLevel level, bool plain, bool highlight, bool unread) {
            policy.networks[first] = level;
            message.text = "A plain direct message";
            assert(receive() == plain);
            assert(app.model.effects.front().silent == !plain);
            message.text = "MyNick: a highlighted message";
            assert(receive() == highlight);
            assert(app.model.effects.front().silent == !highlight);
            assert((visibleUnreadCount(app.model.settings, query) > 0) == unread);
        };
        check(NotificationLevel::All, true, true, true);
        check(NotificationLevel::Highlights, false, true, true);
        check(NotificationLevel::Silent, false, false, true);
        check(NotificationLevel::Muted, false, false, false);
        assert(query.unread == 8 && ui_logic::unreadMentionCount(app.model, query) == 4);

        query.setConversationNotificationLevel(NotificationLevel::All);
        message.text = "Away from the nickname";
        assert(receive() == 1 && app.model.effects.back().sourceBuffer == query.id);
        message.history = true;
        assert(receive() == 0 && app.model.effects.empty());
        message.history = false;
        message.own = true;
        message.target = query.target;
        assert(receive() == 0);
        message.own = false;
        app.action({"read-all", {}, {}, {}});
        assert(query.unread == 0 && !ui_logic::hasUnreadMention(app.model, query));

        message.target = "#notification-policy";
        message.text = "A plain channel message";
        policy.networks.erase(first);
        assert(receive() == 0);
        policy.networks[first] = NotificationLevel::All;
        assert(receive() == 1);
        policy.networks[first] = NotificationLevel::Muted;

        policy.rules = {{"launch window", "test only, rehearsal", first, "#[Ops]"}};
        auto &room = app.buffer(first, "#[Ops]");
        auto &other = app.buffer(second, "#[Ops]");
        message.target = "#{OPS}";
        message.text = "The LAUNCH WINDOW opens";
        assert(receive() == 0 && room.messages.back().mention);
        message.text = "LAUNCH WINDOW — test only";
        assert(receive() == 0 && !room.messages.back().mention);
        message.text = "LAUNCH WINDOW rehearsal";
        assert(receive() == 0 && !room.messages.back().mention);
        message.server = second;
        message.text = "The LAUNCH WINDOW opens";
        assert(receive() == 0 && !other.messages.back().mention);
        assert(visibleUnreadCount(app.model.settings, other) == 1);

        Message original;
        original.id = "retained-own";
        original.nick = "OldNick";
        original.own = true;
        original.text = "Original body";
        original.timestamp = message.timestamp - 60;
        app.storage_.append(room.id, original);
        original.own = false;
        app.storage_.append(other.id, original);
        message.reply = original.id;
        message.text = "Understood";
        assert(receive() == 0 && !other.messages.back().mention);
        message.server = first;
        assert(receive() == 0 && room.messages.back().mention);
        const string replyId = message.id;
        assert(app.storage_.message(room.id, replyId)->mention);
        message.history = true;
        assert(receive() == 0 && room.messages.back().mention);
        message.reply = "missing";
        assert(receive() == 0 && !room.messages.back().mention);
        message.reply = original.id;
        message.own = true;
        assert(receive() == 0 && !room.messages.back().mention);

        app.refreshMentions();
        assert(visibleUnreadCount(app.model.settings, room) == 0 &&
               ui_logic::unreadMentionCount(app.model, room) == 3);
        app.messageCount_ -= room.messages.size();
        room.messages.clear();
        app.recount(room);
        assert(room.unread == 0 && ui_logic::hasUnreadMention(app.model, room));
        app.action({"read-all", {}, {}, {}});
        assert(!ui_logic::hasUnreadMention(app.model, room));
        assert(app.save());
        Model restored;
        app.storage_.load(restored);
        assert(restored.settings.notifications == policy);
        assert(restored.buffers.at(query.id).conversationNotificationLevel() == NotificationLevel::All);
    }

    static void chatControls() {
        Application app;
        app.model = Model{};
        app.messageCount_ = 0;
        app.model.settings.retentionDays = 0;
        app.model.settings.typingSend = false;
        app.model.now = 100;
        app.model.networks["chat-controls"].nick = "Me";
        auto &room = app.buffer("chat-controls", "#room");
        auto &other = app.buffer(room.server, "Friend", "query");
        auto &utility = app.buffer(room.server, "*server*", "server");
        ServerConfig config;
        config.name = room.server;
        config.channels = {room.target};
        app.model.servers = {config};
        room.joined = true;
        room.draft = "raw unsent draft";
        room.readMarker = "2026-01-01T00:00:00Z";
        const string marker = room.readMarker;
        app.model.activeBuffer = other.id;
        app.model.settings.workspace["visible_buffers"] = room.id;
        app.action({"mute_buffer", room.id, "on", {}});
        assert(room.muted && !other.muted && room.joined && room.draft == "raw unsent draft");
        app.action({"mute_buffer", room.id, "on", {}}); // Explicit sets are idempotent.
        app.action({"mute_buffer", "", "off", {}});
        app.action({"mute_buffer", "missing/chat", "on", {}});
        app.action({"mute_buffer", utility.id, "on", {}});
        app.action({"mute_buffer", room.id, "toggle", {}});
        assert(room.muted && !other.muted && !utility.muted);

        Event incoming;
        incoming.type = "message";
        incoming.server = room.server;
        incoming.target = room.target;
        incoming.nick = "Speaker";
        incoming.text = "Me: retained mention";
        incoming.id = "muted-live";
        incoming.timestamp = 1793836800;
        incoming.time = "2026-11-05T00:00:00Z";
        app.reduce(incoming);
        assert(room.messages.size() == 1 && room.unread == 1 && room.messages.back().mention);
        assert(room.messages.back().mentionNick == "Me");
        assert(app.model.effects.size() == 1 && app.model.effects.back().type == "mention" &&
               app.model.effects.back().silent);
        assert(room.readMarker == marker);
        Event ownEffect = incoming;
        ownEffect.type = "send";
        ownEffect.own = true;
        app.effect(ownEffect, room);
        assert(app.model.effects.back().type == "send" && app.model.effects.back().silent);
        app.model.networks[room.server].state = "Ready";
        Event disconnected;
        disconnected.type = "state";
        disconnected.server = room.server;
        disconnected.text = "Disconnected";
        app.reduce(disconnected);
        assert(app.model.effects.back().type == "state" && !app.model.effects.back().silent);
        room.joined = true;
        app.model.effects.clear();
        app.model.activeBuffer = room.id;
        app.action({"archive_buffer", room.id, "on", {}});
        assert(room.archived && room.joined && app.model.activeBuffer == utility.id &&
               room.draft == "raw unsent draft" && room.readMarker == marker &&
               app.model.servers.front().channels == vector<string>{room.target});
        assert(app.storage_.message(room.id, incoming.id));
        Model restored;
        app.storage_.load(restored);
        assert(restored.buffers.at(room.id).muted && restored.buffers.at(room.id).archived &&
               restored.buffers.at(room.id).draft == room.draft &&
               restored.buffers.at(room.id).readMarker == marker &&
               restored.activeBuffer == utility.id);
        app.model.settings.workspace.erase("visible_buffers");
        incoming.id = "muted-archived-arrival";
        app.reduce(incoming);
        assert(room.archived && room.unread == 2 && app.model.status.empty());
        app.action({"mute_buffer", room.id, "off", {}});
        assert(room.archived && !room.muted);
        incoming.history = true;
        incoming.id = "archived-history";
        app.reduce(incoming);
        assert(room.archived);
        incoming.history = false;
        incoming.own = true;
        incoming.nick = "Me";
        incoming.id = "archived-own";
        app.reduce(incoming);
        assert(room.archived);
        incoming.own = false;
        incoming.nick = "Speaker";
        incoming.id = "archived-history"; // A replayed ID is not a new arrival.
        app.reduce(incoming);
        assert(room.archived);
        setFoolRule(app.model, {incoming.nick, room.server, FoolDisplay::Hidden});
        app.model.settings.bufferFools[room.id] = true;
        app.model.settings.foolUnread = true;
        app.tick(app.model.now);
        assert(room.unread == 0);
        incoming.id = "archived-fool";
        app.reduce(incoming);
        assert(room.archived && room.unread == 0 && room.messages.back().id == incoming.id);
        app.model.settings.foolRules.clear();
        app.model.settings.bufferFools.erase(room.id);
        app.model.settings.foolUnread = false;
        app.tick(app.model.now);
        // Retained replay outside the in-memory window must not count as new activity.
        Message older;
        older.id = "durable-only";
        older.nick = incoming.nick;
        older.text = incoming.text;
        older.timestamp = incoming.timestamp;
        app.storage_.append(room.id, older);
        incoming.id = older.id;
        app.reduce(incoming);
        assert(room.archived);
        incoming.id = "unmuted-new-arrival";
        app.model.effects.clear();
        app.reduce(incoming);
        assert(!room.archived && room.unread == 6 &&
               std::any_of(app.model.effects.begin(), app.model.effects.end(),
                           [](const auto &e) { return e.type == "notify" && !e.silent; }));
        app.storage_.load(restored);
        assert(!restored.buffers.at(room.id).archived && !restored.buffers.at(room.id).muted &&
               app.storage_.history(room.id, 20).size() == room.messages.size());
        assert(app.model.status == "New message in #room");
        auto &sameTarget = app.buffer("chat-controls-other", room.target);
        app.action({"mute_buffer", sameTarget.id, "on", {}});
        assert(sameTarget.muted && app.model.status == "New message in #room");

        app.action({"notification_buffer", sameTarget.id, "Silent", {}});
        app.storage_.load(restored);
        assert(restored.buffers.at(sameTarget.id).conversationNotificationLevel() ==
               NotificationLevel::Silent);

        // Queued origin IDs survive a rename; losing an origin must never target selection.
        app.model.actions = {{"mute_buffer", room.id, "on", {}},
                             {"archive_buffer", room.id, "on", {}}};
        const string oldId = room.id;
        app.renameBuffer(oldId, "#renamed");
        app.dispatchActions();
        auto &renamed = app.buffer("chat-controls", "#renamed");
        assert(renamed.muted && renamed.archived && renamed.joined && !other.muted);
        assert(app.model.status.empty());

        app.action({"mute_buffer", sameTarget.id, "off", {}});
        auto parallel = incoming;
        parallel.server = sameTarget.server;
        parallel.id = "parallel-arrival";
        app.reduce(parallel);
        assert(app.model.status == "New message in #room");
        app.model.status = "Unrelated status feedback";
        app.action({"mute_buffer", sameTarget.id, "on", {}});
        assert(sameTarget.muted && app.model.status == "Unrelated status feedback");

        other.archived = false;
        other.muted = false;
        app.renameBuffer(renamed.id, other.target);
        assert(other.muted && !other.archived && other.joined &&
               other.draft == "raw unsent draft" && !other.messages.empty());
        app.model.activeBuffer = other.id;
        app.action({"archive_buffer", oldId, "on", {}});
        assert(!other.archived);
        auto &source = app.buffer("chat-controls", "Second", "query");
        source.archived = true;
        source.muted = false;
        other.archived = true;
        app.renameBuffer(source.id, other.target);
        assert(other.archived && other.muted);
        // The old whole-application save performed a second prune after committing flags.
        // Make that second pass fail: the action must perform only its atomic save.
        Message maintenance;
        maintenance.id = "flag-maintenance-first";
        maintenance.nick = "Fixture";
        maintenance.text = "expired fixture";
        maintenance.timestamp = 1;
        app.storage_.append(other.id, maintenance);
        sqlite3 *fault = nullptr;
        const auto database =
            std::filesystem::path(std::getenv("XDG_DATA_HOME")) / "blastirc/state.sqlite3";
        assert(sqlite3_open(database.c_str(), &fault) == SQLITE_OK);
        assert(
            sqlite3_exec(
                fault,
                "CREATE TRIGGER first_flag_prune AFTER DELETE ON messages "
                "WHEN OLD.id='flag-maintenance-first' BEGIN "
                "INSERT INTO messages(buffer,id,nick,text,time,reply,label,timestamp,received_at,"
                "sort_time,own,pending,deleted,mention,action,presence) VALUES("
                "OLD.buffer,'flag-maintenance-second','Fixture','','','','',1,1,1,0,0,0,0,0,0); "
                "END;"
                "CREATE TRIGGER reject_second_flag_prune BEFORE DELETE ON messages "
                "WHEN OLD.id='flag-maintenance-second' BEGIN "
                "SELECT RAISE(FAIL,'second maintenance pass rejected'); END;",
                nullptr, nullptr, nullptr) == SQLITE_OK);
        app.model.settings.retentionDays = 1;
        app.action({"mute_buffer", other.id, "off", {}});
        assert(!other.muted);
        sqlite3_stmt *persistedFlag = nullptr;
        assert(sqlite3_prepare_v2(fault, "SELECT muted FROM buffers WHERE id=?", -1, &persistedFlag,
                                  nullptr) == SQLITE_OK);
        assert(sqlite3_bind_text(persistedFlag, 1, other.id.c_str(), -1, SQLITE_TRANSIENT) ==
               SQLITE_OK);
        assert(sqlite3_step(persistedFlag) == SQLITE_ROW &&
               sqlite3_column_int(persistedFlag, 0) == 0);
        sqlite3_finalize(persistedFlag);
        assert(!app.save()); // The independently requested maintenance really does fail.
        assert(!other.muted);
        assert(sqlite3_exec(fault,
                            "DROP TRIGGER first_flag_prune;"
                            "DROP TRIGGER reject_second_flag_prune;",
                            nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(fault);
        app.model.settings.retentionDays = 0;
        other.muted = true;
        // Failed persistence must not claim that a requested change succeeded.
        app.savingAllowed_ = false;
        app.action({"mute_buffer", other.id, "off", {}});
        assert(other.muted && !app.model.status.empty());
        app.action({"archive_buffer", other.id, "off", {}});
        assert(other.archived);
        Action send{"send", other.id, "unprefixed recovery", {}};
        send.attributes["reply-nick"] = "Speaker";
        other.draft.clear();
        app.action(send);
        assert(other.draft == "unprefixed recovery");
        // Network rejection metadata already includes the /me command marker.
        other.draft.clear();
        Event action;
        action.type = "action";
        action.server = other.server;
        action.target = other.target;
        action.nick = "Me";
        action.text = "waves";
        action.label = "raw-action-rejection";
        action.own = true;
        action.tags["pending"] = "1";
        app.reduce(action);
        Event failure = action;
        failure.type = "error";
        failure.text = "synthetic action rejection";
        failure.tags = {{"send-failed", "1"}, {"original-text", "/me waves"}};
        app.reduce(failure);
        assert(other.draft == "/me waves");
        // A late multiline downgrade must recover full raw text, not its old wire prefix.
        other.draft.clear();
        Event multiline = action;
        multiline.type = "message";
        multiline.text = "Speaker: first\nsecond";
        multiline.label = "raw-late-retry";
        multiline.tags = {{"pending", "1"},
                          {"submission", multiline.label},
                          {"submission-complete", "1"},
                          {"submission-parts", "1"},
                          {"original-text", "first\nsecond"}};
        app.reduce(multiline);
        multiline.text = "Speaker: first";
        multiline.tags.erase("submission-complete");
        multiline.tags.erase("submission-parts");
        multiline.tags["original-text"] = "first";
        app.reduce(multiline);
        failure.label = multiline.label;
        failure.tags = {{"send-failed", "1"}};
        app.reduce(failure);
        assert(other.draft == "first\nsecond");
    }
    static void foolPolicy() {
        Application app;
        app.model = Model{};
        app.messageCount_ = 0;
        app.model.now = 100;
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        app.model.settings.typingSend = false;
        app.model.settings.foolRules = {{"Noisy["}, {"Caret^"}};
        auto &network = app.model.networks["fool-policy"];
        network.nick = "Me";
        auto &room = app.buffer("fool-policy", "#room");
        app.model.activeBuffer = room.id;
        app.model.settings.workspace["visible_buffers"] = room.id;
        assert(isFool(app.model, room.server, "nOISY{") &&
               isFool(app.model, "unknown-network", "CARET~") &&
               !isFool(app.model, room.server, ""));
        Event support;
        support.type = "network";
        support.server = room.server;
        support.tags = {{"kind", "isupport"}, {"CASEMAPPING", "ascii"}};
        app.reduce(support);
        assert(!isFool(app.model, room.server, "Noisy{") &&
               isFool(app.model, room.server, "NOISY["));
        support.tags["CASEMAPPING"] = "strict-rfc1459";
        app.reduce(support);
        assert(isFool(app.model, room.server, "Noisy{") &&
               !isFool(app.model, room.server, "Caret~"));
        support.tags["CASEMAPPING"] = "unknown-mapping";
        app.reduce(support);
        assert(isFool(app.model, room.server, "Caret~"));

        for (const auto style : {FoolDisplay::Minimized, FoolDisplay::Blurred, FoolDisplay::Dimmed,
                                 FoolDisplay::Hidden}) {
            app.model.settings.foolDisplay = style;
            assert(effectiveFoolDisplay(app.model, room, "Noisy{") == style);
            app.model.settings.bufferFools[room.target] = true;
            assert(effectiveFoolDisplay(app.model, room, "Noisy{") == FoolDisplay::Shown);
            app.model.settings.bufferFools[room.id] = false;
            assert(effectiveFoolDisplay(app.model, room, "Noisy{") == FoolDisplay::Hidden);
            app.model.settings.bufferFools[room.target] = false;
            app.model.settings.bufferFools[room.id] = true;
            assert(effectiveFoolDisplay(app.model, room, "Noisy{") == FoolDisplay::Shown);
            app.model.settings.bufferFools.clear();
            assert(effectiveFoolDisplay(app.model, room, "Noisy{") == style);
        }

        Event message;
        message.type = "message";
        message.server = room.server;
        message.target = room.target;
        message.nick = "Noisy{";
        message.id = "fool-retained";
        message.text = "Me: retained verbatim";
        message.timestamp = 1793836800;
        message.time = "2026-11-05T00:00:00Z";
        app.reduce(message);
        assert(room.messages.size() == 1 && room.messages.back().text == message.text &&
               room.messages.back().mention && room.unread == 0 && app.model.effects.empty());
        const auto stored = app.storage_.message(room.id, message.id);
        assert(stored && stored->text == message.text && stored->nick == message.nick &&
               stored->mention);
        app.refreshMentions();
        const auto &foolMentions = app.model.mentionSources.at(room.id).messages;
        assert(foolMentions.size() == 1 && foolMentions.front().id == message.id &&
               foolMentions.front().mention && app.model.effects.empty());
        assert(!std::ranges::any_of(app.model.buffers.at(GlobalMentionsBufferId).messages,
                                    [&](const Message &row) {
                                        return row.sourceBuffer == room.id &&
                                               row.sourceId == message.id;
                                    }) &&
               !ui_logic::hasUnreadMention(app.model, room));

        Event typing = message;
        typing.type = "typing";
        typing.text = "active";
        app.reduce(typing);
        assert(room.typing.empty());
        typing.nick = "Speaker";
        app.reduce(typing);
        assert(room.typing.contains("Speaker"));
        app.model.settings.foolRules.push_back({"speaker"});
        app.tick(101);
        assert(room.typing.empty() && app.model.effects.empty());

        message.nick = "Friend";
        message.id = "friend-mention";
        app.reduce(message);
        assert(room.unread == 1 && room.messages.back().mention &&
               std::any_of(app.model.effects.begin(), app.model.effects.end(),
                           [](const auto &event) { return event.type == "notify"; }));
        app.model.effects.clear();
        app.model.settings.foolUnread = true;
        app.tick(102);
        assert(room.unread == 1 && app.model.effects.empty());
        app.model.settings.foolDisplay = FoolDisplay::Dimmed;
        app.tick(103);
        assert(room.unread == 2 && app.model.effects.empty());
        message.nick = "Noisy{";
        message.id = "fool-counted";
        app.reduce(message);
        assert(room.unread == 3 && app.model.effects.empty());
        assert(ui_logic::unreadMentionCount(app.model, room) == 1);
        app.model.settings.bufferFools[room.id] = false;
        app.tick(104);
        assert(room.unread == 1 && app.model.effects.empty());
        app.model.settings.bufferFools.clear();
        app.model.settings.foolUnread = false;
        app.tick(105);
        assert(room.unread == 1 && room.readMarker.empty());
        app.model.settings.foolRules.clear();
        app.tick(106);
        assert(room.unread == 3 && app.model.effects.empty());
        app.model.settings.foolRules.push_back({"Noisy["});
        app.tick(107);
        assert(room.unread == 1);

        // Own sends must retain send effects even if our nick is listed globally.
        network.nick = "Noisy{";
        message.id = "fool-own-send";
        message.own = true;
        app.reduce(message);
        assert(room.messages.back().own && room.unread == 1 && !app.model.effects.empty());
        app.model.effects.clear();
        message.own = false;
        network.nick = "Me";
        message.history = true;
        message.timestamp -= 60;
        message.time = "2026-11-04T23:59:00Z";
        message.id = "fool-history";
        app.reduce(message);
        assert(app.model.effects.empty() && room.unread == 1 &&
               std::any_of(room.messages.begin(), room.messages.end(), [](const auto &row) {
                   return row.id == "fool-history" && row.history &&
                          row.text == "Me: retained verbatim";
               }));

        Event renamed = message;
        renamed.history = false;
        renamed.type = "join";
        renamed.nick = "Friend";
        renamed.id = "structured-nick-join";
        renamed.text.clear();
        app.reduce(renamed);
        renamed.type = "nick";
        renamed.id = "structured-nick-change";
        renamed.text = "NewFriend[";
        app.reduce(renamed);
        const auto nickRow = std::find_if(room.messages.begin(), room.messages.end(),
                                          [&](const auto &row) { return row.id == renamed.id; });
        assert(nickRow != room.messages.end() && nickRow->activity == ActivityKind::Nick &&
               nickRow->activityTarget == renamed.text);
        const auto savedNick = app.storage_.message(room.id, renamed.id);
        assert(savedNick && savedNick->activity == ActivityKind::Nick &&
               savedNick->activityTarget == renamed.text);

        // Muted moderator redactions invalidate participation without producing FX,
        // and remove the old speaker evidence after a structured nick transfer.
        const auto speakerKey = room.id + "\n" + app.fold(room.server, "NewFriend[");
        assert(app.activity_.contains(speakerKey));
        const auto identityRevision = room.messagesRevision;
        const auto participationRevision = room.participationRevision;
        Event redact = message;
        redact.history = false;
        redact.type = "redact";
        redact.nick = "Noisy{";
        redact.id = "friend-mention";
        app.model.effects.clear();
        app.reduce(redact);
        assert(room.participationRevision == participationRevision + 1 &&
               room.messagesRevision == identityRevision && app.model.effects.empty() &&
               !app.activity_.contains(speakerKey));
        const auto deletedSpeaker = app.storage_.message(room.id, redact.id);
        assert(deletedSpeaker && deletedSpeaker->deleted);
        app.reduce(redact);
        assert(room.participationRevision == participationRevision + 1);

        // A scoped Always hidden rule stays quiet through Show fools, without losing history
        // or affecting the same nick on another network.
        const string other = "fool-policy-other";
        app.model.networks[other].nick = "Me";
        const string quietId = room.server + "/relay{";
        setFoolRule(app.model, {"Relay[", room.server, FoolDisplay::Hidden});
        app.model.settings.foolUnread = true;
        app.model.settings.bufferFools[quietId] = true;
        Event dm = message;
        dm.history = false;
        dm.target = "Me";
        dm.nick = "RELAY{";
        dm.id = "retained-quiet-dm";
        dm.text = "Me: private relay output";
        typing.server = dm.server;
        typing.target = dm.target;
        typing.nick = dm.nick;
        app.reduce(typing);
        assert(!app.model.buffers.contains(quietId));
        app.reduce(dm);
        auto &quiet = app.model.buffers.at(quietId);
        assert(quiet.archived && quiet.unread == 0 && app.model.activeBuffer == room.id &&
               app.model.effects.empty() && quiet.messages.back().text == dm.text);
        const auto source = app.storage_.sourceBuffer(quiet.id);
        assert(source && source->archived && !sourceBodyVisible(app.model, *source, dm.nick));

        app.messageCount_ -= quiet.messages.size();
        quiet.messages.clear();
        app.reviseMessages(quiet);
        assert(app.loadLocalHistory(quiet, 10, {}) == 1 && quiet.messages.front().history &&
               quiet.messages.front().text == dm.text && quiet.unread == 0);
        app.action({"search", quiet.id, "private relay", {}});
        assert(app.model.buffers.at(room.server + "/*search*").messages.empty());

        dm.server = other;
        app.reduce(dm);
        const auto &ordinary = app.model.buffers.at(other + "/relay{");
        assert(!ordinary.archived && ordinary.unread == 1 &&
               std::ranges::any_of(app.model.effects, [&](const Event &effect) {
                   return effect.type == "notify" && effect.sourceBuffer == ordinary.id;
               }));
        setFoolRule(app.model, {"relay{", room.server, FoolDisplay::Dimmed});
        app.tick(108);
        assert(quiet.archived && quiet.unread == 1 && app.model.effects.empty() &&
               !ui_logic::hasUnreadMention(app.model, quiet));
        app.action({"search", quiet.id, "private relay", {}});
        const auto &results = app.model.buffers.at(room.server + "/*search*");
        assert(results.messages.size() == 1 && results.messages.front().sourceId == dm.id);
        setFoolRule(app.model, {"Relay[", room.server, FoolDisplay::Hidden});
        app.tick(109);
        assert(results.messages.empty() && quiet.unread == 0 &&
               quiet.messages.front().text == dm.text && app.model.effects.empty());
    }
    static void collections() {
        Application app;
        app.model = Model{};
        app.messageCount_ = 0;
        app.model.now = 100;
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        Event support;
        support.type = "network";
        support.server = "collections-two";
        support.tags = {{"kind", "isupport"}, {"CASEMAPPING", "ascii"}};
        app.reduce(support);
        auto &first = app.buffer("collections-one", "Peer[");
        auto &second = app.buffer("collections-two", "Peer[");
        const auto firstId = first.id, secondId = second.id;
        const auto one = first.server, two = second.server;
        Event post;
        post.type = "message";
        post.nick = "Peer[";
        post.id = "same-message-id";
        post.text = "Shared literal % text";
        post.timestamp = 100;
        post.server = one;
        post.target = first.target;
        app.reduce(post);
        post.server = two;
        app.reduce(post);
        app.action({"global-search", {}, "%", {}, 0, {{"target", "Peer["}}});
        auto &search = app.model.buffers.at(GlobalSearchBufferId);
        assert(search.messages.size() == 2 && search.messages[0].id != search.messages[1].id);
        for (const auto &row : search.messages) {
            app.action({"search-jump", search.id, row.id, {}});
            assert(app.model.activeBuffer == row.sourceBuffer &&
                   app.model.pendingSourceJump.buffer == row.sourceBuffer &&
                   app.model.pendingSourceJump.message == post.id);
        }
        app.action({"global-search", {}, {}, {}, 0, {{"sender", "PEER{"}}});
        assert(search.messages.size() == 1 && search.messages.front().sourceBuffer == firstId);
        app.model.settings.foolRules = {{"Peer["}};
        app.model.settings.foolDisplay = FoolDisplay::Blurred;
        app.refreshMentions();
        assert(search.messages.empty());
        app.model.settings.foolRules.clear();

        app.action({"bookmark", firstId, post.id, {}});
        app.action({"bookmark", secondId, post.id, {}});
        app.action({"bookmarks", {}, {}, {}});
        auto &bookmarkFeed = app.model.buffers.at(BookmarksBufferId);
        setFoolRule(app.model, {"Peer[", one, FoolDisplay::Hidden});
        app.model.settings.bufferFools[firstId] = true;
        app.refreshMentions();
        assert(bookmarkFeed.messages.size() == 1 &&
               bookmarkFeed.messages.front().sourceBuffer == secondId &&
               app.storage_.message(firstId, post.id)->text == post.text);
        app.model.settings.foolRules.clear();
        app.model.settings.bufferFools.erase(firstId);
        app.refreshMentions();
        assert(bookmarkFeed.messages.size() == 2);
        app.renameBuffer(firstId, "Renamed");
        const auto renamedId = one + "/renamed";
        {
            auto batch = app.storage_.historyWrite();
            Message padding;
            padding.nick = "Other";
            padding.text = "More recent history";
            padding.timestamp = 101;
            for (int i = 0; i < 250; ++i) {
                padding.id = "padding-" + std::to_string(i);
                app.storage_.append(renamedId, padding);
            }
            batch.commit();
        }
        app.action({"close_buffer", renamedId, {}, {}});
        {
            Storage reopened;
            const auto rows = reopened.collection(app.model, Collection::Bookmarks, {}, {});
            assert(rows.size() == 2 && std::any_of(rows.begin(), rows.end(), [&](const auto &row) {
                return row.sourceBuffer == renamedId && row.sourceTarget == "Renamed";
            }));
        }
        app.action({"bookmarks", {}, {}, {}});
        const auto &bookmarks = app.model.buffers.at(BookmarksBufferId);
        const auto bookmarked = std::find_if(bookmarks.messages.begin(), bookmarks.messages.end(),
                                             [&](const auto &row) { return row.sourceBuffer == renamedId; });
        assert(bookmarked != bookmarks.messages.end());
        app.action({"search-jump", bookmarks.id, bookmarked->id, {}});
        assert(app.model.activeBuffer == renamedId && app.model.buffers.contains(renamedId));
        const auto &landed = app.model.buffers.at(renamedId).messages;
        assert(landed.size() <= 201 && landed.front().id == post.id);

        app.action({"whois", renamedId, "Peer[", {}});
        const auto request = app.model.whoisProfile.requestId;
        app.action({"private-note", {}, "private\nline", request});
        app.action({"whois", secondId, "Peer[", {}});
        assert(app.model.whoisProfile.privateNote.empty());
        app.action({"private-note", {}, "wrong profile", request});
        assert(app.model.whoisProfile.privateNote.empty());
        app.action({"private-note", {}, "other network", app.model.whoisProfile.requestId});
        app.action({"whois", renamedId, "PEER{", {}});
        assert(app.model.whoisProfile.privateNote == "private\nline");
        app.action({"whois", secondId, "PEER[", {}});
        assert(app.model.whoisProfile.privateNote == "other network");
        app.action({"whois", secondId, "PEER{", {}});
        assert(app.model.whoisProfile.privateNote.empty());
        {
            Storage reopened;
            assert(reopened.nickNote(one, "peer{") == "private\nline" &&
                   reopened.nickNote(two, "peer[") == "other network" &&
                   reopened.nickNote(two, "peer{").empty());
        }

        auto &chat = app.model.buffers.at(renamedId);
        app.model.networks[one].nick = "Me";
        post.server = one;
        post.target = chat.target;
        post.id = "old-own-post";
        post.nick = "Me";
        post.own = true;
        post.text = "An old post";
        app.reduce(post);
        Event mention = post;
        mention.id = "newer-mention";
        mention.nick = "Visitor";
        mention.text = "Me: hello";
        mention.timestamp = 200;
        mention.own = false;
        app.reduce(mention);
        Event reaction = mention;
        reaction.type = "reaction";
        reaction.id = post.id;
        reaction.text = "+1";
        reaction.time = "2026-11-07T04:05:06.123456789Z";
        reaction.tags["msgid"] = "reaction-add";
        app.reduce(reaction);
        app.refreshMentions();
        auto &activity = app.model.buffers.at(GlobalMentionsBufferId);
        assert(activity.messages.front().reactionActor == "Visitor" &&
               activity.messages.front().sourceId == post.id &&
               activity.messages.front().time == reaction.time);
        const auto savedReaction = activity.messages.front();
        setFoolRule(app.model, {"Visitor", one, FoolDisplay::Blurred});
        app.refreshMentions();
        assert(std::ranges::none_of(activity.messages, [&](const Message &row) {
            return row.sourceBuffer == renamedId &&
                   (row.reactionActor == reaction.nick || row.nick == reaction.nick);
        }));
        app.model.settings.foolRules.clear();
        app.refreshMentions();
        assert(activity.messages.front() == savedReaction);
        reaction.history = true;
        app.reduce(reaction);
        app.refreshMentions();
        assert(activity.messages.front() == savedReaction &&
               std::count_if(activity.messages.begin(), activity.messages.end(),
                             [&](const auto &row) { return row.id == savedReaction.id; }) == 1);
        app.action({"activity-filter", {}, {}, "Reactions", 0,
                    {{"server", one}, {"target", "renamed"}, {"sender", "VISITOR"}}});
        assert(activity.messages.size() == 1);
        app.action({"search-jump", activity.id, activity.messages.front().id, {}});
        assert(app.model.pendingSourceJump.buffer == renamedId &&
               app.model.pendingSourceJump.message == post.id);
        Event removal = reaction;
        removal.time = "2026-11-07T04:05:06.123456790Z";
        removal.tags = {{"msgid", "reaction-remove"}, {"remove", "1"}};
        app.reduce(removal);
        app.reduce(reaction);
        app.refreshMentions();
        assert(activity.messages.empty() && app.storage_.message(renamedId, post.id)->reactions.empty());
        reaction.time = "2026-11-07T04:05:06.123456791Z";
        reaction.tags["msgid"] = "reaction-readd";
        app.reduce(reaction);
        app.refreshMentions();
        assert(activity.messages.size() == 1 && activity.messages.front().id != savedReaction.id);

        Event redaction = post;
        redaction.type = "redact";
        app.reduce(redaction);
        app.refreshMentions();
        assert(activity.messages.empty());
        redaction.id = "same-message-id";
        app.reduce(redaction);
        app.refreshMentions();
        assert(bookmarks.messages.size() == 1 && bookmarks.messages.front().sourceBuffer == secondId);
        app.model.settings.retentionDays = 1;
        app.storage_.prune(app.model.settings);
        app.refreshMentions();
        assert(bookmarks.messages.empty() && !app.storage_.message(secondId, redaction.id));
    }

    static void retainedMentions() {
        Application app;
        app.model = Model{};
        app.messageCount_ = 0;
        app.model.now = 100;
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        app.model.settings.typingSend = false;
        app.model.networks["mentions-one"].nick = "Me";
        app.model.networks["mentions-two"].nick = "Me";
        auto &first = app.buffer("mentions-one", "#room");
        auto &second = app.buffer("mentions-two", "#room");
        app.model.activeBuffer = first.id;
        app.model.settings.workspace["visible_buffers"] = first.id;
        first.draft = "unfinished reply";
        first.readMarker = second.readMarker = "2026-11-04T23:59:00Z";

        Event incoming;
        incoming.type = "message";
        incoming.server = first.server;
        incoming.target = first.target;
        incoming.nick = "Speaker";
        incoming.text = "Me: incoming mention";
        incoming.id = "same-raw-id";
        incoming.timestamp = 1793836800;
        incoming.time = "2026-11-05T00:00:00Z";
        app.reduce(incoming);
        incoming.server = second.server;
        incoming.timestamp += 1;
        incoming.time = "2026-11-05T00:00:01Z";
        app.reduce(incoming);

        incoming.server = first.server;
        incoming.id = "own-mention";
        incoming.own = true;
        app.reduce(incoming);
        incoming.own = false;
        incoming.id = "deleted-mention";
        app.reduce(incoming);
        Event redact = incoming;
        redact.type = "redact";
        app.reduce(redact);
        incoming.id = "not-a-whole-nick";
        incoming.text = "SomeMeSuffix is not your nick";
        app.reduce(incoming);
        assert(app.save());

        // Legacy unclassified mentions outside the loaded tail must be backfilled too.
        for (int i = 0; i < 225; ++i) {
            Message old;
            old.id = "older-mention-" + std::to_string(i);
            old.nick = "Speaker";
            old.text = "hello, mE!";
            old.timestamp = 1793836400 + i;
            app.storage_.append(first.id, old);
        }
        const auto tail = app.storage_.history(first.id, 200);
        app.messageCount_ -= first.messages.size();
        first.messages.assign(tail.begin(), tail.end());
        app.messageCount_ += first.messages.size();
        app.reviseMessages(first);
        assert(first.messages.size() == 200 &&
               std::none_of(first.messages.begin(), first.messages.end(),
                            [](const auto &row) { return row.id == "older-mention-0"; }));
        app.refreshMentions();
        const auto &sources = app.model.mentionSources;
        assert(sources.at(first.id).messages.size() == 226 &&
               sources.at(first.id).messages.front().id == "older-mention-0" &&
               sources.at(first.id).messages.back().id == "same-raw-id" &&
               sources.at(second.id).messages.size() == 1);
        const auto backfilled = app.storage_.message(first.id, "older-mention-0");
        assert(backfilled && backfilled->mention && backfilled->mentionNick == "Me");
        const auto &feed = app.model.buffers.at(GlobalMentionsBufferId);
        const Message *firstRow = nullptr, *secondRow = nullptr;
        for (const auto &row : feed.messages) {
            if (row.sourceBuffer != first.id && row.sourceBuffer != second.id)
                continue;
            assert(row.sourceId != "own-mention" && row.sourceId != "deleted-mention" &&
                   row.sourceId != "not-a-whole-nick");
            if (row.sourceId == "same-raw-id") {
                if (row.sourceBuffer == first.id)
                    firstRow = &row;
                else
                    secondRow = &row;
            }
        }
        assert(firstRow && secondRow && firstRow->id != secondRow->id &&
               firstRow->sourceServer == first.server && secondRow->sourceServer == second.server &&
               firstRow->sourceTarget == first.target && secondRow->sourceTarget == second.target);
        assert(resolveMessageSource(app.model, feed, *firstRow) == &first);
        const auto sourceKind = first.kind;
        first.kind = "search";
        assert(!resolveMessageSource(app.model, feed, *firstRow));
        first.kind = sourceKind;
        for (bool Message::*flag :
             {&Message::own, &Message::presence, &Message::deleted, &Message::mention}) {
            auto forged = *firstRow;
            forged.*flag = !(forged.*flag);
            assert(!resolveMessageSource(app.model, feed, forged));
        }
        const auto *original = sourceMessage(app.model, first.id, firstRow->sourceId);
        assert(original && resolveMessageSource(app.model, first, *original) == &first);
        auto spoofedOriginal = *original;
        spoofedOriginal.sourceId = firstRow->sourceId;
        assert(!resolveMessageSource(app.model, first, spoofedOriginal));
        assert(std::find_if(feed.messages.begin(), feed.messages.end(), [&](const auto &row) {
                   return row.id == secondRow->id;
               }) < std::find_if(feed.messages.begin(), feed.messages.end(), [&](const auto &row) {
                   return row.id == firstRow->id;
               }));

        const auto firstMarker = first.readMarker, secondMarker = second.readMarker;
        const auto firstUnread = first.unread, secondUnread = second.unread;
        app.action({"global-mentions", {}, {}, {}});
        app.model.settings.workspace["visible_buffers"] = GlobalMentionsBufferId;
        app.action({"read", GlobalMentionsBufferId, {}, {}});
        assert(app.model.activeBuffer == GlobalMentionsBufferId && feed.kind == "mentions" &&
               first.readMarker == firstMarker && second.readMarker == secondMarker &&
               first.unread == firstUnread && second.unread == secondUnread);
        const auto saveRequest = ++app.model.settingsSaveRequest;
        app.action({"save", GlobalMentionsBufferId, {}, {}, saveRequest});
        assert(app.model.settingsSaveResult.requestId == saveRequest &&
               app.model.settingsSaveResult.success);

        // A failed redaction save must outrank stale durable history.
        const auto stale = app.storage_.message(first.id, "older-mention-1");
        assert(stale && !stale->deleted &&
               std::none_of(first.messages.begin(), first.messages.end(),
                            [&](const auto &row) { return row.id == stale->id; }));
        auto tombstone = *stale;
        tombstone.deleted = true;
        tombstone.text.clear();
        Buffer unsaved;
        unsaved.id = first.id;
        unsaved.server = first.server;
        unsaved.target = first.target;
        unsaved.kind = first.kind;
        unsaved.messages.push_back(tombstone);
        app.unsavedSources_[first.id] = std::move(unsaved);
        app.reviseMessages(first);
        Event reaction = incoming;
        reaction.type = "reaction";
        reaction.id = stale->id;
        reaction.text = "+1";
        app.reduce(reaction);
        const auto afterReaction = app.storage_.message(first.id, stale->id);
        assert(afterReaction && afterReaction->reactions.empty() &&
               app.unsavedSources_.at(first.id).messages.front().deleted);
        app.refreshMentions();
        assert(std::none_of(feed.messages.begin(), feed.messages.end(), [&](const auto &row) {
            return row.sourceBuffer == first.id && row.sourceId == stale->id;
        }));
        const auto beforeTombstoneJump = app.model.pendingSourceJump.revision;
        app.action({"source-jump", first.id, stale->id, {}});
        assert(app.model.pendingSourceJump.revision == beforeTombstoneJump &&
               app.model.activeBuffer == GlobalMentionsBufferId);
        app.insert(first, *stale, false);
        const auto restored = std::find_if(first.messages.begin(), first.messages.end(),
                                           [&](const auto &row) { return row.id == stale->id; });
        assert(restored != first.messages.end() && restored->deleted && restored->text.empty() &&
               restored->reactions.empty());

        const auto initialRevision = app.model.pendingSourceJump.revision;
        app.action({"source-jump", first.id, "older-mention-0", {}});
        assert(app.model.activeBuffer == first.id && first.draft == "unfinished reply" &&
               app.model.pendingSourceJump.revision == initialRevision + 1 &&
               app.model.pendingSourceJump.buffer == first.id &&
               app.model.pendingSourceJump.message == "older-mention-0" &&
               std::count_if(first.messages.begin(), first.messages.end(),
                             [](const auto &row) {
                                 return row.id == "older-mention-0" && row.mention;
                             }) == 1 &&
               second.messages.size() == 1 && second.messages.front().id == "same-raw-id");

        const auto pending = app.model.pendingSourceJump;
        app.action({"source-jump", first.id, "deleted-mention", {}});
        assert(app.model.pendingSourceJump.revision == pending.revision &&
               app.model.pendingSourceJump.buffer == pending.buffer &&
               app.model.pendingSourceJump.message == pending.message);
        app.command(first, "/clear");
        assert(first.messages.empty());
        assert(first.draft == "unfinished reply");
        assert(!app.storage_.message(first.id, "older-mention-0"));
        assert(app.model.pendingSourceJump.revision > pending.revision);
        assert(app.model.pendingSourceJump.buffer.empty());
        assert(app.model.pendingSourceJump.message.empty());
        const auto clearedRequest = app.model.pendingSourceJump;
        app.action({"global-mentions", {}, {}, {}});
        app.action({"source-jump", first.id, "older-mention-0", {}});
        assert(first.messages.empty());
        assert(first.draft == "unfinished reply");
        assert(!app.storage_.message(first.id, "older-mention-0"));
        assert(app.model.activeBuffer == GlobalMentionsBufferId);
        assert(app.model.pendingSourceJump.revision == clearedRequest.revision);
        assert(app.model.pendingSourceJump.buffer.empty());
        assert(app.model.pendingSourceJump.message.empty());

        const auto secondId = second.id;
        app.renameBuffer(secondId, "#ROOM");
        app.refreshMentions();
        assert(second.id == secondId && second.target == "#ROOM" &&
               app.model.mentionSources.at(secondId).target == second.target);
        const auto &renamedFeed = app.model.buffers.at(GlobalMentionsBufferId).messages;
        assert(std::any_of(renamedFeed.begin(), renamedFeed.end(), [&](const auto &row) {
            return row.sourceBuffer == secondId && row.sourceId == "same-raw-id" &&
                   row.sourceTarget == second.target;
        }));

        // Equal server timestamps preserve durable insertion order, not lexical IDs,
        // even when the newer row is already loaded and the older row is not.
        Message tied;
        tied.id = "z-tie-first";
        tied.nick = "Speaker";
        tied.text = "Me: first at this instant";
        tied.timestamp = 1793836802;
        tied.time = "2026-11-05T00:00:02.123456789Z";
        app.storage_.append(second.id, tied);
        incoming.server = second.server;
        incoming.target = second.target;
        incoming.id = "a-tie-second";
        incoming.text = "Me: second at this instant";
        incoming.timestamp = tied.timestamp;
        incoming.time = tied.time;
        app.reduce(incoming);
        app.action({"source-jump", second.id, tied.id, {}});
        assert(app.model.pendingSourceJump.buffer == second.id &&
               app.model.pendingSourceJump.message == tied.id && second.messages.size() == 3 &&
               second.messages[1].id == tied.id && second.messages[2].id == incoming.id);

        // Provisional own sends belong only to queued-send recovery, never this cache.
        app.savingAllowed_ = false;
        Message unsavedOwn;
        unsavedOwn.id = "unsaved-own-pending";
        unsavedOwn.own = unsavedOwn.pending = true;
        unsavedOwn.text = "recover through queued sends";
        assert(!app.store(second, unsavedOwn, false) && app.unsavedSources_.empty());
        Message unsavedIncoming;
        unsavedIncoming.id = "unsaved-incoming";
        unsavedIncoming.nick = "Speaker";
        unsavedIncoming.text = "Me: retain incoming history";
        app.model.networks[second.server].nick.clear();
        assert(!app.store(second, unsavedIncoming, false));
        const auto &cached = app.unsavedSources_.at(second.id);
        assert(cached.server == second.server && cached.target == second.target &&
               cached.messages.size() == 1 && cached.messages.front().id == unsavedIncoming.id &&
               !cached.messages.front().own);
        app.insert(second, unsavedIncoming, false);
        app.refreshMentions();
        assert(!cached.messages.front().mention);
        app.model.networks[second.server].nick = "Me";
        app.refreshMentions();
        assert(cached.messages.front().mention && second.messages.back().mention);
        assert(cached.messages.front().mentionNick == "Me" &&
               second.messages.back().mentionNick == "Me");
        app.model.networks[second.server].nick = "DifferentNick";
        app.refreshMentions();
        assert(cached.messages.front().mentionNick == "Me" &&
               second.messages.back().mentionNick == "Me");
        const auto &retained = app.model.mentionSources.at(second.id).messages;
        assert(cached.messages.front().mention && second.messages.back().mention &&
               std::any_of(retained.begin(), retained.end(), [&](const auto &row) {
                   return row.id == unsavedIncoming.id && row.mention;
               }));
    }
    static void caseMappingFacts() {
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        app.model.settings.retentionDays = 0;
        app.model.settings.presence = PresenceMode::Smart;
        auto &network = app.model.networks["mapping-facts"];
        network.nick = "Me[";
        assert(network.caseMapping == "rfc1459");
        const string originalId = app.buffer("mapping-facts", "#[Room]").id;
        bool observedRename = false;
        app.model.bufferWillRename = [&](const string &from, const string &to) {
            observedRename = true;
            assert(network.caseMapping == "ascii" && app.fold("mapping-facts", "[") == "[");
            assert(from == originalId && to == "mapping-facts/#[room]" &&
                   app.model.buffers.contains(from) && !app.model.buffers.contains(to));
        };
        Event support;
        support.type = "network";
        support.server = "mapping-facts";
        support.tags = {{"kind", "isupport"}, {"CASEMAPPING", "ascii"}};
        app.reduce(support);
        assert(observedRename && network.caseMapping == "ascii" &&
               !app.model.buffers.contains(originalId));
        app.model.bufferWillRename = {};
        auto &asciiRoom = app.buffer(support.server, "#[Room]");
        Event join;
        join.type = "join";
        join.server = support.server;
        join.target = asciiRoom.target;
        join.nick = "Me{";
        join.id = "ascii-not-own";
        app.reduce(join);
        assert(!asciiRoom.joined && !asciiRoom.messages.back().own);
        join.nick = "Me[";
        join.id = "ascii-own";
        app.reduce(join);
        assert(asciiRoom.joined && asciiRoom.messages.back().own);

        support.tags["CASEMAPPING"] = "strict-rfc1459";
        app.reduce(support);
        assert(network.caseMapping == "strict-rfc1459" && app.fold(support.server, "[^") == "{^");
        network.nick = "Me^";
        auto &strictRoom = app.buffer(support.server, "#strict");
        join.target = strictRoom.target;
        join.nick = "Me~";
        join.id = "strict-not-own";
        app.reduce(join);
        assert(!strictRoom.joined && !strictRoom.messages.back().own);
        support.tags["CASEMAPPING"] = "rfc1459";
        app.reduce(support);
        assert(network.caseMapping == "rfc1459" && app.fold(support.server, "^") == "~");
        join.id = "rfc-own";
        app.reduce(join);
        assert(strictRoom.joined && strictRoom.messages.back().own);

        support.tags["CASEMAPPING"] = "ascii";
        app.reduce(support);
        support.tags = {{"kind", "isupport"}, {"-CASEMAPPING", ""}};
        app.reduce(support);
        assert(network.caseMapping == "rfc1459" && app.fold(support.server, "[^") == "{~");
        support.tags = {{"kind", "isupport"}, {"CASEMAPPING", "strict-rfc1459"}};
        app.reduce(support);
        support.tags = {{"kind", "isupport"}};
        app.reduce(support);
        assert(network.caseMapping == "rfc1459");
        support.tags["CASEMAPPING"] = "ascii";
        app.reduce(support);
        Event connecting;
        connecting.type = "state";
        connecting.server = support.server;
        connecting.text = "Connecting";
        app.reduce(connecting);
        assert(network.caseMapping == "rfc1459" && app.fold(support.server, "[^") == "{~");
    }
    static void truthfulActivity() {
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        app.messageCount_ = 0;
        app.model.now = 100;
        app.model.settings.retentionDays = 0;
        app.model.settings.presence = PresenceMode::Smart;
        app.model.networks["activity"].nick = "Me";
        auto &room = app.buffer("activity", "#activity");
        app.model.activeBuffer = room.id;
        app.model.settings.workspace["visible_buffers"] = room.id;
        Event event;
        event.server = room.server;
        event.target = room.target;
        event.timestamp = 1770000000;
        event.time = "2026-02-02T02:40:00Z";
        auto expectRow = [&](const Event &input, ActivityKind kind,
                             const string &text) -> const Message & {
            const auto found = std::find_if(room.messages.begin(), room.messages.end(),
                                            [&](const auto &row) { return row.id == input.id; });
            assert(found != room.messages.end());
            const auto &row = *found;
            assert(row.id == input.id && row.nick == input.nick && row.time == input.time &&
                   row.timestamp == input.timestamp && row.text == text && row.presence &&
                   row.activity == kind && !row.action && row.history == input.history);
            return row;
        };
        event.type = "join";
        event.nick = "Quiet";
        event.id = "quiet-join";
        app.reduce(event);
        expectRow(event, ActivityKind::Join, "Quiet joined #activity");
        assert(room.messages.size() == 1 && app.model.effects.empty());
        event.type = "part";
        event.id = "quiet-part";
        event.text = "leaving for lunch";
        app.reduce(event);
        expectRow(event, ActivityKind::Part, "Quiet left #activity — leaving for lunch");
        assert(room.messages.size() == 2 && app.model.effects.empty());
        event.type = "join";
        event.id = "quiet-rejoin";
        event.text.clear();
        app.reduce(event);
        event.type = "nick";
        event.id = "quiet-nick";
        event.text = "Renamed";
        app.reduce(event);
        assert(
            expectRow(event, ActivityKind::Nick, "Quiet is now known as Renamed").activityTarget ==
            "Renamed");
        event.type = "quit";
        event.id = "quiet-quit";
        event.nick = "Renamed";
        event.text = "connection closed";
        auto &query = app.buffer(event.server, event.nick);
        auto &otherQuery = app.buffer("other-activity", event.nick);
        Event typing;
        typing.type = "typing";
        typing.nick = "rENAMED";
        typing.text = "active";
        for (const auto *buffer : {&room, &query, &otherQuery}) {
            typing.server = buffer->server;
            typing.target = buffer->target;
            app.reduce(typing);
            assert(buffer->typing.contains(typing.nick));
        }
        assert(query.nicks.empty());
        auto historicalQuit = event;
        historicalQuit.history = true;
        historicalQuit.target.clear();
        app.reduce(historicalQuit);
        assert(query.typing.contains(typing.nick));
        app.reduce(event);
        expectRow(event, ActivityKind::Quit, "Renamed quit: connection closed");
        assert(room.typing.empty() && query.typing.empty() && query.messages.empty() &&
               otherQuery.typing.contains(typing.nick));
        assert(room.messages.size() == 5 && app.model.effects.empty());
        app.tick(111);
        assert(room.messages.size() == 5 && app.model.effects.empty());

        // /me remains an action, never an inferred presence/activity event.
        event.type = "action";
        event.id = "real-action";
        event.text = "joined the dance";
        app.reduce(event);
        const auto action = std::find_if(room.messages.begin(), room.messages.end(),
                                         [&](const auto &row) { return row.id == event.id; });
        assert(action != room.messages.end() && action->action && !action->presence &&
               action->activity == ActivityKind::None);
        app.model.effects.clear();

        // Live casemapped self JOINs update membership without live activity;
        // replayed self JOINs do not insert rows or replace live member metadata.
        app.model.networks["activity"].nick = "[Me]";
        app.model.networks["activity"].caseMapping = "rfc1459";
        room.joined = false;
        event.type = "join";
        event.nick = "{mE}";
        event.id = "own-live-join";
        event.tags = {{"account", "live-account"}};
        app.reduce(event);
        const auto &ownJoin = expectRow(event, ActivityKind::Join, "{mE} joined #activity");
        const auto self = std::find_if(room.nicks.begin(), room.nicks.end(),
                                       [&](const auto &nick) { return nick.name == event.nick; });
        assert(room.joined && self != room.nicks.end() && self->account == "live-account" &&
               ownJoin.own && app.model.effects.empty());
        const auto members = room.nicks.size();
        room.joined = false;
        event.history = true;
        event.id = "own-history-join";
        event.tags["account"] = "historical-account";
        const auto beforeHistoricalSelf = room.messages.size();
        app.reduce(event);
        const auto historicalSelf =
            std::find_if(room.messages.begin(), room.messages.end(),
                         [&](const auto &row) { return row.id == event.id; });
        assert(historicalSelf == room.messages.end() &&
               room.messages.size() == beforeHistoricalSelf && !room.joined &&
               room.nicks.size() == members && self->account == "live-account" &&
               app.model.effects.empty());
        event.history = false;
        app.model.networks["activity"].nick = "Me";

        // Neither ordering lets a self JOIN consume the other member's aggregate effect.
        for (const bool selfFirst : {true, false}) {
            const auto before = room.messages.size();
            event.tags = {{"batch", selfFirst ? "self-first" : "self-last"},
                          {"batch-type", "netjoin"}};
            for (int i = 0; i < 2; ++i) {
                const bool own = (i == 0) == selfFirst;
                event.nick = own ? "mE" : "Other";
                event.id = (selfFirst ? "self-first-" : "self-last-") + std::to_string(i);
                app.reduce(event);
                assert(expectRow(event, ActivityKind::Join, event.nick + " joined #activity").own ==
                       own);
                if (own && i == 0)
                    assert(app.model.effects.empty());
            }
            assert(room.messages.size() == before + 2 && app.model.effects.size() == 1 &&
                   app.model.effects.front().type == "join" &&
                   app.model.effects.front().nick == "Other" && !app.model.effects.front().own);
            app.tick(app.model.now + 11);
            assert(app.model.effects.empty());
        }

        // Explicit batches retain every original member, never a synthetic summary row.
        for (const bool joins : {true, false}) {
            const auto before = room.messages.size();
            for (int i = 0; i < 3; ++i) {
                event.type = joins ? "join" : "quit";
                event.nick = "Split" + std::to_string(i);
                event.id = (joins ? "netjoin-" : "netsplit-") + std::to_string(i);
                event.text = joins ? "" : "irc.one.example irc.two.example";
                event.timestamp = 1770000010 + i;
                event.time = "2026-02-02T02:40:1" + std::to_string(i) + "Z";
                event.tags = {{"batch", joins ? "join-batch" : "split-batch"},
                              {"batch-type", joins ? "netjoin" : "netsplit"}};
                app.reduce(event);
                assert(room.messages.size() == before + i + 1);
                expectRow(event, joins ? ActivityKind::Join : ActivityKind::Quit,
                          event.nick + (joins ? " joined #activity"
                                              : " quit: irc.one.example irc.two.example"));
            }
            assert(app.model.effects.size() == 1 &&
                   app.model.effects.front().type == (joins ? "join" : "netsplit"));
            app.tick(app.model.now + 11);
            assert(room.messages.size() == before + 3 && app.model.effects.empty());
            app.model.effects.clear();
        }

        // Hidden still suppresses strangers, including explicit batches.
        app.model.settings.presence = PresenceMode::Hidden;
        const auto beforeHidden = room.messages.size();
        event.tags.clear();
        event.nick = "Hidden";
        for (const auto *type : {"join", "nick", "part", "join", "quit"}) {
            event.type = type;
            event.id = "hidden-" + string(type);
            event.text = event.type == "nick" ? "Hidden" : "hidden reason";
            app.reduce(event);
            assert(room.messages.size() == beforeHidden && app.model.effects.empty());
        }
        for (const bool joins : {true, false}) {
            event.type = joins ? "join" : "quit";
            event.id = joins ? "hidden-netjoin" : "hidden-netsplit";
            event.tags = {{"batch", joins ? "hidden-join" : "hidden-split"},
                          {"batch-type", joins ? "netjoin" : "netsplit"}};
            app.reduce(event);
            assert(room.messages.size() == beforeHidden && app.model.effects.empty());
        }
        event.tags.clear();
        event.type = "join";
        event.nick = "Me";
        event.id = "hidden-own";
        app.reduce(event);
        assert(expectRow(event, ActivityKind::Join, "Me joined #activity").own &&
               app.model.effects.empty());
        event.type = "part";
        event.id = "hidden-own-part";
        event.own = true;
        app.reduce(event);
        assert(expectRow(event, ActivityKind::Part, "Me left #activity — hidden reason").own &&
               app.model.effects.size() == 1 && app.model.effects.front().type == "part");
        event.type = "join";
        event.own = false;
        event.nick = "Forced";
        event.id = "hidden-forced";
        event.tags["force-presence"] = "1";
        app.reduce(event);
        expectRow(event, ActivityKind::Join, "Forced joined #activity");
        assert(room.messages.size() == beforeHidden + 3 && app.model.effects.size() == 2 &&
               app.model.effects.back().nick == "Forced");

        app.model.settings.presence = PresenceMode::Smart;
        app.model.effects.clear();
        event.tags.clear();
        event.type = "message";
        event.nick = "Speaker";
        event.id = "speaker-first";
        event.text = "hello";
        app.reduce(event);
        app.model.effects.clear();
        event.type = "join";
        event.id = "speaker-join";
        const auto beforeSpeaker = room.messages.size();
        app.reduce(event);
        expectRow(event, ActivityKind::Join, "Speaker joined #activity");
        assert(app.model.effects.size() == 1);
        event.type = "message";
        event.id = "speaker-again";
        event.text = "still here";
        app.reduce(event);
        assert(room.messages.size() == beforeSpeaker + 2 && app.model.effects.size() == 2 &&
               std::count_if(room.messages.begin(), room.messages.end(),
                             [](const auto &row) { return row.id == "speaker-join"; }) == 1);

        app.model.effects.clear();
        event.history = true;
        event.nick = "Historical";
        const auto beforeHistory = room.messages.size();
        const auto beforeHistoryMembers = room.nicks.size();
        const auto beforeHistoryJoined = room.joined;
        const auto beforeHistoryNick = app.model.networks["activity"].nick;
        for (const string type : {"join", "part", "nick", "quit"}) {
            event.type = type;
            event.id = "history-activity-" + string(type);
            event.text = "original history reason";
            app.reduce(event);
            const auto found = std::find_if(room.messages.begin(), room.messages.end(),
                                            [&](const auto &row) { return row.id == event.id; });
            assert(found == room.messages.end() && room.nicks.size() == beforeHistoryMembers &&
                   room.joined == beforeHistoryJoined &&
                   app.model.networks["activity"].nick == beforeHistoryNick &&
                   std::none_of(room.nicks.begin(), room.nicks.end(),
                                [&](const auto &nick) { return nick.name == event.nick; }));
        }
        assert(room.messages.size() == beforeHistory && app.model.effects.empty());

        app.model.networks["activity"].nick = "[Me]";
        for (const string type : {"part", "kick"}) {
            const bool kick = type == "kick";
            auto &channel = app.buffer(room.server, "#" + type);
            Event departure;
            departure.server = channel.server;
            departure.target = channel.target;
            departure.type = "join";
            departure.nick = "[Me]";
            app.reduce(departure);
            auto names = departure;
            names.type = "names";
            names.params = {"[Me]", "Leaves", "Stays"};
            app.reduce(names);
            assert(channel.joined && app.namesCache_.contains(channel.id) &&
                   app.namesInProgress_.contains(channel.id));
            typing.server = channel.server;
            typing.target = channel.target;
            for (const auto *nick : {"Leaves", "Stays"}) {
                typing.nick = nick;
                app.reduce(typing);
            }

            departure.type = type;
            departure.nick = kick ? "Stays" : "{mE}";
            if (kick)
                departure.params = {channel.target, "{mE}"};
            departure.history = true;
            app.reduce(departure);
            assert(channel.joined && channel.nicks.size() == 3 && channel.typing.size() == 2 &&
                   app.namesCache_.contains(channel.id) &&
                   app.namesInProgress_.contains(channel.id));

            auto otherDeparture = departure;
            otherDeparture.history = false;
            otherDeparture.nick = kick ? "[Me]" : "lEAVES";
            otherDeparture.own = kick;
            if (kick)
                otherDeparture.params[1] = "lEAVES";
            app.reduce(otherDeparture);
            assert(channel.joined && channel.nicks.size() == 2 &&
                   std::none_of(channel.nicks.begin(), channel.nicks.end(),
                                [](const auto &nick) { return nick.name == "Leaves"; }) &&
                   channel.typing.size() == 1 && channel.typing.contains("Stays"));

            departure.history = false;
            app.reduce(departure);
            assert(!channel.joined && channel.nicks.empty() && channel.typing.empty() &&
                   !app.namesCache_.contains(channel.id) &&
                   !app.namesInProgress_.contains(channel.id));
        }
    }
    static void smartPresenceAfterRestart() {
        Buffer room;
        room.id = "smart-restart/#room";
        room.server = "smart-restart";
        room.target = room.title = "#room";
        room.kind = "channel";
        // Startup drops activity older than seven days relative to the wall clock.
        const auto at = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
        {
            Storage storage;
            Model cached;
            storage.load(cached);
            cached.settings.retentionDays = 0;
            cached.settings.presence = PresenceMode::Smart;
            storage.saveSettings(cached.settings);
            storage.prune(cached.settings);
            auto write = storage.historyWrite();
            Message row;
            row.text = "chat";
            for (int i = 0; i < 5; ++i) {
                row.id = "steady-" + std::to_string(i);
                row.nick = i % 2 ? "Steady[" : "STEADY{";
                row.timestamp = at - 900 - i;
                storage.append(room.id, row, {}, 0, false, &room);
            }
            row.nick = "Filler";
            row.timestamp = at - 600;
            for (int i = 0; i < 200; ++i) {
                row.id = "filler-" + std::to_string(i);
                storage.append(room.id, row);
            }
            row.timestamp = at - 1;
            row.id = row.nick = "Redacted";
            row.deleted = true;
            storage.append(room.id, row);
            row.deleted = false;
            row.id = row.nick = "PresenceOnly";
            row.presence = true;
            storage.append(room.id, row);
            row.presence = false;
            row.id = row.nick = "Provisional";
            row.own = row.pending = true;
            storage.append(room.id, row);
            write.commit();
        }

        Application app;
        app.savingAllowed_ = false;
        app.model.activeBuffer = room.id;
        app.model.settings.workspace["visible_buffers"] = room.id;
        app.model.effects.clear();
        const auto &transcript = app.model.buffers.at(room.id).messages;
        assert(std::none_of(transcript.begin(), transcript.end(),
                            [](const auto &row) { return row.id.starts_with("steady-"); }));
        Event join;
        join.type = "join";
        join.server = room.server;
        join.target = room.target;
        join.timestamp = at;
        for (const char *nick : {"Redacted", "PresenceOnly", "Provisional", "sTeAdY{"}) {
            join.nick = nick;
            join.id = "join-" + join.nick;
            app.reduce(join);
        }
        assert(app.model.effects.size() == 1 && app.model.effects.front().id == join.id &&
               app.model.effects.front().type == "join");
        app.storage_.clearLocalData(LocalData::All);
    }
    static void globalRead() {
        RenameDrainPeer peer;
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        Identity identity;
        identity.nick = "Me";
        ServerConfig server;
        server.name = "global-read";
        server.host = "127.0.0.1";
        server.port = peer.port;
        server.tls = false;
        app.model.identities = {identity};
        app.model.servers = {server};
        app.clients_[server.name] = std::make_unique<NetworkClient>(server, identity);
        auto &client = *app.clients_.at(server.name);
        client.start();
        peer.accept();
        peer.expect("CAP", {"LS", "302"});
        peer.send(":server CAP * LS :draft/read-marker");
        peer.expect("NICK", {identity.nick});
        peer.expect("USER", {identity.username, "0", "*", identity.realname});
        peer.expect("CAP", {"REQ", "draft/read-marker"});
        peer.send(":server CAP Me ACK :draft/read-marker");
        peer.expect("CAP", {"END"});
        peer.send(":server 001 Me :Welcome");
        peer.send(":server 376 Me :End of MOTD");
        const auto deadline = RenameDrainPeer::Clock::now() + std::chrono::seconds(3);
        while (app.model.networks[server.name].state != "Ready") {
            for (const auto &event : client.poll())
                app.reduce(event);
            RenameDrainPeer::require(RenameDrainPeer::Clock::now() < deadline,
                                     "Global-read registration deadline expired");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        auto &room = app.buffer(server.name, "#room");
        auto &offline = app.buffer("global-read-offline", "Peer", "query");
        auto &archived = app.buffer("global-read-offline", "#archived");
        auto &search = app.buffer(server.name, "*search*", "search");
        Message row;
        row.id = "global-read-message";
        row.time = "2026-11-05T00:00:00.900Z";
        row.text = "keep this history";
        room.messages.push_back(row);
        room.unread = 3;
        room.draft = "keep this draft";
        search.messages.push_back(row);
        app.action({"read", search.id, {}, {}});
        Event remoteRead;
        remoteRead.type = "read";
        remoteRead.server = search.server;
        remoteRead.target = search.target;
        remoteRead.text = row.time;
        app.reduce(remoteRead);
        assert(search.readMarker.empty() && !app.storage_.sourceBuffer(search.id));
        row.id = "local:global-read";
        row.time.clear();
        offline.messages.push_back(row);
        offline.unread = 2;
        offline.muted = true;
        archived.messages.push_back(row);
        archived.unread = 1;
        archived.archived = true;
        app.model.settings.activityPreviews = false;
        row.pending = true;
        room.messages.push_back(row);
        row.pending = false;
        row.presence = true;
        room.messages.push_back(row);
        search.unread = 9;
        app.model.activeBuffer = room.id;
        app.action({"read-all", {}, {}, {}, 1});
        peer.expect("MARKREAD", {"#room", "timestamp=2026-11-05T00:00:00.900Z"});
        assert(app.model.readAllResult.requestId == 1 && app.model.readAllResult.success);
        assert(room.unread == 0 && room.readMarker == "2026-11-05T00:00:00.900Z");
        assert(offline.unread == 0 && offline.readMarker == "local:local:global-read");
        assert(archived.unread == 0 && archived.readMarker == offline.readMarker);
        assert(search.unread == 9 && search.readMarker.empty());
        assert(room.messages.size() == 3 && room.draft == "keep this draft" &&
               app.model.activeBuffer == room.id);
        Model reloaded;
        app.storage_.load(reloaded);
        assert(reloaded.buffers.at(room.id).readMarker == room.readMarker &&
               reloaded.buffers.at(offline.id).readMarker == offline.readMarker &&
               reloaded.buffers.at(archived.id).readMarker == archived.readMarker);

        // A real database write failure leaves the failed buffer retryable and
        // cannot overwrite failure feedback with a blanket success message.
        sqlite3 *db = nullptr;
        const auto database =
            std::filesystem::path(std::getenv("XDG_DATA_HOME")) / "blastirc/state.sqlite3";
        assert(sqlite3_open(database.c_str(), &db) == SQLITE_OK);
        assert(sqlite3_exec(db,
                            "CREATE TRIGGER reject_global_read BEFORE UPDATE OF read_marker "
                            "ON buffers WHEN NEW.id='global-read/#room' BEGIN "
                            "SELECT RAISE(FAIL, 'read marker rejected'); END;",
                            nullptr, nullptr, nullptr) == SQLITE_OK);
        room.messages.front().time = "2026-11-05T00:00:01.900Z";
        room.unread = 1;
        offline.unread = 1;
        app.action({"read-all", {}, {}, {}, 2});
        assert(app.model.readAllResult.requestId == 2 && !app.model.readAllResult.success);
        assert(room.unread == 1 && room.readMarker == "2026-11-05T00:00:00.900Z");
        assert(offline.unread == 0 &&
               app.model.status.find("read marker rejected") != string::npos);
        assert(sqlite3_exec(db, "DROP TRIGGER reject_global_read", nullptr, nullptr, nullptr) ==
               SQLITE_OK);
        sqlite3_close(db);
        app.action({"read-all", {}, {}, {}});
        peer.expect("MARKREAD", {"#room", "timestamp=2026-11-05T00:00:01.900Z"});
        assert(room.unread == 0 && room.readMarker == room.messages.front().time);
        // Disconnected clients remain retained for reconnect; they reject
        // enqueues but must not prevent durable local read advancement.
        app.stopClient(server.name);
        assert(app.client(server.name) && app.model.networks.at(server.name).state != "Ready");
        room.messages.front().time = "2026-11-05T00:00:02.900Z";
        room.unread = 1;
        app.action({"read-all", {}, {}, {}});
        assert(room.unread == 0 && room.readMarker == room.messages.front().time &&
               app.model.status == "All buffers marked as read");
        Model disconnectedReload;
        app.storage_.load(disconnectedReload);
        assert(disconnectedReload.buffers.at(room.id).readMarker == room.readMarker);
    }
    static void durableGlobalRead() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("durable-global-read", "#room");
        Event message;
        message.type = "message";
        message.server = room.server;
        message.target = room.target;
        message.nick = "Peer";
        message.id = "loaded-before";
        message.time = "2026-11-05T00:00:00.900Z";
        message.timestamp = *irc::parseTimestamp(message.time);
        message.text = "older loaded island";
        app.reduce(message);
        assert(room.unread == 1);

        Message stored;
        stored.id = "stored-latest";
        stored.nick = message.nick;
        stored.text = "newer retained message outside the loaded window";
        stored.timestamp = message.timestamp + 2;
        app.storage_.append(room.id, stored, {}, 0, false, &room);
        app.action({"read-all", {}, {}, {}});
        assert(room.unread == 0 && room.readMarker == "local:stored-latest" &&
               room.messages.back().id == message.id);

        Event remoteRead = message;
        remoteRead.type = "read";
        remoteRead.text = "2026-11-05T00:00:01.000Z";
        app.reduce(remoteRead);
        message.id = "old-replay";
        message.time = remoteRead.text;
        ++message.timestamp;
        message.text = "caught up behind the read boundary";
        message.history = true;
        app.reduce(message);
        app.action({"read", room.id, {}, {}});
        assert(room.unread == 0 && room.readMarker == "local:stored-latest");

        message.id = "newer-live";
        message.time.clear();
        message.timestamp = stored.timestamp;
        message.text = "arrived after Mark all read in the same second";
        message.history = false;
        app.reduce(message);
        assert(room.unread == 1 && app.save());

        Application restored;
        const auto &reopened = restored.model.buffers.at(room.id);
        assert(reopened.readMarker == "local:stored-latest" && reopened.unread == 1);
    }

    static void visibleReadBoundary() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("visible-read", "#room");
        Event message;
        message.type = "message";
        message.server = room.server;
        message.target = room.target;
        message.nick = "Peer";
        message.time = "2026-11-05T00:00:00.900Z";
        message.timestamp = *irc::parseTimestamp(message.time);
        message.id = "seen";
        message.text = "visible before the backend caught up";
        app.reduce(message);
        message.id = "unseen";
        message.text = "arrived on the backend at the same timestamp";
        app.reduce(message);
        assert(room.unread == 2);
        app.action({"read", room.id, "seen", {}});
        assert(room.readMarker == "local:seen" && room.unread == 1);
        app.action({"read", room.id, "missing", {}});
        assert(room.readMarker == "local:seen" && room.unread == 1);
        Model saved;
        app.storage_.load(saved);
        assert(saved.buffers.at(room.id).unread == 1);
        app.action({"read", room.id, "unseen", {}});
        assert(room.readMarker == message.time && room.unread == 0);
    }

    static void queryRenameReadMarker() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        Event message;
        message.type = "message";
        message.server = "query-rename-read";
        app.model.networks[message.server].nick = message.target = "Me";
        message.timestamp = *irc::parseTimestamp("2026-11-05T12:00:00Z");
        message.nick = "New";
        message.text = "Earlier untimed DM";
        app.reduce(message);
        auto &destination = app.buffer(message.server, message.nick, "query");
        app.action({"read", destination.id, {}, {}});
        assert(!destination.unread &&
               destination.readMarker == "local:" + destination.messages.back().id);

        message.nick = "Old";
        message.text = "Later untimed DM";
        ++message.timestamp;
        app.reduce(message);
        auto &source = app.buffer(message.server, message.nick, "query");
        const auto oldId = source.id;
        app.action({"read", oldId, {}, {}});
        const auto laterMarker = source.readMarker;
        assert(!source.unread && laterMarker == "local:" + source.messages.back().id);
        // The cache does not contain this durable unread suffix.
        Message unread;
        unread.nick = message.nick;
        unread.text = "Unread suffix";
        unread.timestamp = message.timestamp;
        for (int i = 0; i < 300; ++i) {
            unread.id = "unread-" + std::to_string(i);
            ++unread.timestamp;
            app.storage_.append(oldId, unread);
        }

        Event rename;
        rename.type = "nick";
        rename.server = message.server;
        rename.nick = message.nick;
        rename.text = destination.target;
        app.reduce(rename);
        assert(!app.findBuffer(oldId) && !destination.unread &&
               destination.readMarker == laterMarker);
        Storage reopened;
        Model restored;
        reopened.load(restored);
        assert(!restored.buffers.contains(oldId));
        const auto &merged = restored.buffers.at(destination.id);
        assert(merged.messages.size() == 200 && merged.unread == 300 &&
               merged.readMarker == laterMarker);
    }
    static void historyReadyWithoutIsupport() {
        for (const int numeric : {376, 422}) {
            RenameDrainPeer peer;
            Application app;
            app.model = Model{};
            app.savingAllowed_ = false;
            Identity identity;
            identity.nick = "Me";
            ServerConfig config;
            config.name = "history-defaults-" + std::to_string(numeric);
            config.host = "127.0.0.1";
            config.port = peer.port;
            config.tls = false;
            app.model.servers = {config};
            app.clients_[config.name] = std::make_unique<NetworkClient>(config, identity);
            auto &client = *app.clients_.at(config.name);
            client.start();
            peer.accept();
            peer.expect("CAP", {"LS", "302"});
            peer.send(":server CAP * LS :batch draft/chathistory");
            peer.expect("NICK", {identity.nick});
            peer.expect("USER", {identity.username, "0", "*", identity.realname});
            peer.expect("CAP", {"REQ", "batch draft/chathistory"});
            peer.send(":server CAP Me ACK :batch draft/chathistory");
            peer.expect("CAP", {"END"});
            peer.send(":server 001 Me :Welcome");
            peer.fence();
            for (const auto &event : client.poll())
                app.reduce(event);
            app.scheduleHistory();
            assert(app.historyPages_.empty()); // CAP/001 is not settled ISUPPORT.
            // Real MOTD completion, deliberately no 005 or invented ISUPPORT.
            peer.send(":server " + std::to_string(numeric) + " Me :MOTD settled");
            bool fabricatedChannelTypes = false, settled = false;
            const auto wait = [&](const auto &predicate) {
                const auto deadline = RenameDrainPeer::Clock::now() + std::chrono::seconds(5);
                do {
                    for (const auto &event : client.poll()) {
                        if (event.type == "network" && event.tags.contains("kind")) {
                            fabricatedChannelTypes |= event.tags.at("kind") == "isupport" &&
                                                      event.tags.contains("CHANTYPES");
                            settled |= event.tags.at("kind") == "isupport-settled";
                        }
                        app.reduce(event);
                    }
                    app.scheduleHistory();
                    if (predicate())
                        return;
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                } while (RenameDrainPeer::Clock::now() < deadline);
                throw std::runtime_error("History readiness without ISUPPORT timed out");
            };
            wait([&] { return !app.historyPages_.empty(); });
            assert(settled && !fabricatedChannelTypes);
            const auto request = peer.read();
            assert(request.command == "CHATHISTORY" && request.params.size() == 4 &&
                   request.params[0] == "TARGETS");
            peer.send("@draft/chathistory-end :server BATCH +defaults draft/chathistory-targets");
            peer.send("@batch=defaults :server CHATHISTORY TARGETS #unknown "
                      "2026-11-01T00:00:00.000Z");
            peer.send(":server BATCH -defaults");
            wait([&] { return app.historySessions_.at(config.name).planned; });
            assert(
                std::none_of(app.model.buffers.begin(), app.model.buffers.end(),
                             [](const auto &entry) { return entry.second.target == "#unknown"; }));
        }
    }
    static void textReactionAnnotations() {
        RenameDrainPeer peer;
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        Identity identity;
        identity.nick = "Me";
        ServerConfig config;
        config.name = "text-reaction-annotations";
        config.host = "127.0.0.1";
        config.port = peer.port;
        config.tls = false;
        app.model.servers = {config};
        app.clients_[config.name] = std::make_unique<NetworkClient>(config, identity);
        auto &client = *app.clients_.at(config.name);
        client.start();
        peer.accept();
        peer.expect("CAP", {"LS", "302"});
        peer.send(":server CAP * LS :batch message-tags server-time");
        peer.expect("NICK", {identity.nick});
        peer.expect("USER", {identity.username, "0", "*", identity.realname});
        peer.expect("CAP", {"REQ", "batch message-tags server-time"});
        peer.send(":server CAP Me ACK :batch message-tags server-time");
        peer.expect("CAP", {"END"});
        peer.send(":server 001 Me :Welcome");
        peer.send(":server 376 Me :End of MOTD");
        const auto drain = [&] {
            peer.fence();
            auto events = client.poll();
            for (const auto &event : events)
                app.reduce(event);
            return events;
        };
        drain();
        const auto &network = app.model.networks.at(config.name);
        assert(network.state == "Ready" && network.caps.contains("message-tags"));

        peer.send("@msgid=parent;time=2026-11-01T00:00:00.000Z :Peer!u@host PRIVMSG Me :Original");
        peer.send("@msgid=added;+reply=parent;+draft/react=+1 :Peer!u@host PRIVMSG Me :Agreed");
        drain();
        auto &room = app.model.buffers.at(config.name + "/peer");
        const auto row = [&](const string &id) { return sourceMessage(app.model, room.id, id); };
        const auto assertBody = [&](const string &id, const string &body) {
            assert(row(id) && row(id)->text == body && row(id)->reply == "parent");
        };
        assert(room.messages.size() == 2);
        assertBody("added", "Agreed");
        assert(row("parent")->reactions.at("+1") == vector<string>{"Peer"});
        assert(app.storage_.message(room.id, "parent")->reactions.at("+1") ==
               vector<string>{"Peer"});

        peer.send("@msgid=removed;+reply=parent;+draft/unreact=+1 :Peer!u@host PRIVMSG Me :Wait");
        drain();
        assert(room.messages.size() == 3);
        assertBody("removed", "Wait");
        assert(row("parent")->reactions.empty() &&
               app.storage_.message(room.id, "parent")->reactions.empty());

        Event result;
        result.type = "message";
        result.history = true;
        result.server = room.server;
        result.target = room.target;
        result.nick = "Peer";
        result.id = "search-annotation";
        result.reply = "parent";
        result.text = "Old search result";
        result.label = "annotation-search";
        result.tags = {{"search", "1"}, {"+draft/react", "+1"}};
        app.searchRequests_[room.server] = {result.label, room.id, room.server, room.target,
                                            network.sessionGeneration};
        app.reduce(result);
        const auto &results = app.model.buffers.at(config.name + "/*search*");
        assert(results.messages.size() == 1 && results.messages.front().sourceId == result.id &&
               results.messages.front().text == result.text &&
               results.messages.front().reply == result.reply &&
               !results.messages.front().presence && row("parent")->reactions.empty());
        peer.send(":server BATCH +reaction-search soju.im/search Peer");
        peer.send("@batch=reaction-search;+reply=parent;+draft/react=+1 "
                  ":Peer!u@host TAGMSG Me");
        peer.send(":server BATCH -reaction-search");
        const auto searchEvents = drain();
        assert(std::any_of(searchEvents.begin(), searchEvents.end(), [](const auto &event) {
            return event.type == "reaction" && event.tags.contains("search");
        }));
        assert(row("parent")->reactions.empty());

        const auto history = [&](const string &id, const string &wireId, const string &text) {
            peer.send(":server BATCH +" + id + " chathistory Peer");
            peer.send("@batch=" + id + ";msgid=" + wireId +
                      ";time=2026-11-02T00:00:00.000Z;+reply=parent;+draft/react=+1 "
                      ":Peer!u@host PRIVMSG Me :" +
                      text);
            peer.send(":server BATCH -" + id);
            const auto events = drain();
            const auto end = std::find_if(events.begin(), events.end(), [](const auto &event) {
                return event.type == "history_end";
            });
            assert(end != events.end() && end->tags.at("count") == "1" &&
                   end->tags.at("oldest-id") == wireId && end->tags.at("newest-id") == wireId);
        };
        history("repeat-loaded", "added", "Agreed");
        assert(row("parent")->reactions.empty());
        app.messageCount_ -=
            std::erase_if(room.messages, [](const auto &message) { return message.id == "added"; });
        assert(app.storage_.message(room.id, "added") && !row("added"));
        history("repeat-durable", "added", "Agreed");
        assertBody("added", "Agreed");
        assert(row("parent")->reactions.empty() &&
               app.storage_.message(room.id, "parent")->reactions.empty());

        const auto database =
            std::filesystem::path(std::getenv("XDG_DATA_HOME")) / "blastirc/state.sqlite3";
        sqlite3 *fault = nullptr;
        assert(sqlite3_open(database.c_str(), &fault) == SQLITE_OK);
        assert(sqlite3_exec(fault,
                            "CREATE TRIGGER reject_text_annotation BEFORE INSERT ON history_state "
                            "WHEN NEW.buffer='text-reaction-annotations/peer' BEGIN "
                            "SELECT RAISE(ABORT,'text annotation history rejected'); END;",
                            nullptr, nullptr, nullptr) == SQLITE_OK);
        history("annotation-failed", "history-tagged", "History annotation");
        assert(!row("history-tagged") && !app.storage_.message(room.id, "history-tagged") &&
               row("parent")->reactions.empty() &&
               app.storage_.message(room.id, "parent")->reactions.empty());
        assert(sqlite3_exec(fault, "DROP TRIGGER reject_text_annotation", nullptr, nullptr,
                            nullptr) == SQLITE_OK);
        sqlite3_close(fault);
        history("annotation-retry", "history-tagged", "History annotation");
        assertBody("history-tagged", "History annotation");
        assert(row("parent")->reactions.at("+1") == vector<string>{"Peer"});
        assert(app.storage_.message(room.id, "parent")->reactions.at("+1") ==
               vector<string>{"Peer"});
        assert(room.historyState.newest.id == "history-tagged");

        Event ghost;
        ghost.type = "message";
        ghost.server = room.server;
        ghost.target = room.target;
        ghost.nick = identity.nick;
        ghost.own = true;
        ghost.label = "annotation-confirmation";
        ghost.text = "Pending reply";
        ghost.tags["pending"] = "1";
        app.reduce(ghost);
        peer.send("@label=annotation-confirmation;msgid=echo-annotation;+reply=parent;"
                  "+draft/react=ok :Me!u@host PRIVMSG PreviousNick :Pending reply");
        drain();
        assertBody("echo-annotation", "Pending reply");
        assert(!row("echo-annotation")->pending && row("echo-annotation")->own &&
               row("parent")->reactions.at("ok") == vector<string>{"Me"} &&
               !app.model.buffers.contains(config.name + "/previousnick"));

        ghost.label = "annotation-no-msgid";
        ghost.text = "Pending reply without a wire ID";
        app.reduce(ghost);
        const string noIdEcho = "@label=annotation-no-msgid;+reply=parent;+draft/react=idless "
                                ":Me!u@host PRIVMSG Peer :Pending reply without a wire ID";
        peer.send(noIdEcho);
        drain();
        const auto confirmed =
            std::find_if(room.messages.begin(), room.messages.end(),
                         [&](const auto &message) { return message.label == ghost.label; });
        assert(confirmed != room.messages.end() && confirmed->id.starts_with("local:") &&
               !confirmed->pending && confirmed->sendStatus == SendStatus::Confirmed &&
               confirmed->reply == "parent" && confirmed->text == ghost.text &&
               row("parent")->reactions.at("idless") == vector<string>{"Me"});
        peer.send("@+reply=parent;+draft/unreact=idless :Me!u@host TAGMSG Peer");
        drain();
        assert(!row("parent")->reactions.contains("idless"));
        const auto confirmedSize = room.messages.size();
        peer.send(noIdEcho);
        drain();
        assert(room.messages.size() == confirmedSize &&
               !row("parent")->reactions.contains("idless") &&
               !app.storage_.message(room.id, "parent")->reactions.contains("idless"));

        peer.send("@msgid=server-parent :irc.example NOTICE Me :Server parent");
        peer.send("@msgid=server-annotation;+reply=server-parent;+draft/react=ok "
                  ":irc.example NOTICE Me :Server annotation");
        drain();
        const auto serverBuffer = config.name + "/*server*";
        const auto *annotation = sourceMessage(app.model, serverBuffer, "server-annotation");
        const auto *parent = sourceMessage(app.model, serverBuffer, "server-parent");
        assert(annotation && annotation->reply == "server-parent" && parent &&
               parent->reactions.at("ok") == vector<string>{"irc.example"} &&
               !app.model.buffers.contains(config.name + "/irc.example"));
    }
    static void zncReconnectPlaybackCursor() {
        RenameDrainPeer peer;
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        Identity identity;
        identity.nick = "Me";
        ServerConfig config;
        config.name = "znc-reconnect-cursor";
        config.host = "127.0.0.1";
        config.port = peer.port;
        config.tls = false;
        config.bouncer = "znc";
        app.model.servers = {config};
        auto &room = app.buffer(config.name, "Peer", "query");
        Message anchor;
        anchor.id = "opaque-playback-anchor";
        anchor.time = "2026-11-01T00:00:00.125Z";
        room.messages.push_back(anchor);
        room.historyState.newest = {"protocol-anchor", "2026-11-01T00:00:00.124Z"};
        Message ignored = anchor;
        ignored.time = "2027-11-01T00:00:00.000Z";
        ignored.id = "pending-future";
        ignored.pending = true;
        room.messages.push_back(ignored);
        ignored.pending = false;
        ignored.id = "local:future";
        room.messages.push_back(ignored);
        ignored.id = "local-future";
        room.messages.push_back(ignored);
        ignored.id = "invalid-time";
        ignored.time = "not-a-timestamp";
        room.messages.push_back(ignored);
        ignored.id = "older-server-row";
        ignored.time = "2026-10-31T00:00:00.000Z";
        room.messages.push_back(ignored); // Never use vector order as a time highwater.
        app.clients_[config.name] = std::make_unique<NetworkClient>(config, identity);
        auto &client = *app.clients_.at(config.name);
        client.start();
        peer.accept();
        peer.expect("CAP", {"LS", "302"});
        peer.send(":server CAP * LS :batch znc.in/playback");
        peer.expect("NICK", {identity.nick});
        peer.expect("USER", {identity.username, "0", "*", identity.realname});
        peer.expect("CAP", {"REQ", "batch znc.in/playback"});
        peer.send(":server CAP Me ACK :batch znc.in/playback");
        peer.expect("CAP", {"END"});
        peer.send(":server 001 Me :Welcome");
        peer.send(":server 376 Me :End of MOTD");
        const auto deadline = RenameDrainPeer::Clock::now() + std::chrono::seconds(5);
        do {
            for (const auto &event : client.poll())
                app.reduce(event);
            app.requestHistory(room, "", true);
            app.scheduleHistory();
            if (!app.historyPages_.empty())
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (RenameDrainPeer::Clock::now() < deadline);
        assert(!app.historyPages_.empty() && app.historySessions_.empty());
        peer.expect("ZNC", {"*playback", "PLAY Peer 1793491200.125"});
        assert(app.historyPages_.begin()->second.request.direction == HistoryDirection::After);
        assert(app.historyPages_.begin()->second.request.first.id.empty() &&
               app.historyPages_.begin()->second.request.first.time == anchor.time);
        app.cancelHistory(room);
        peer.send(":server BATCH +retired-playback znc.in/playback Peer");
        peer.send(":server BATCH -retired-playback");
        peer.fence(); // Cancellation does not steal an existing unlabeled holder.
        auto &empty = app.buffer(config.name, "NoCache", "query");
        ignored.id = "local:no-trusted-cache";
        ignored.time = "2027-11-01T00:00:00.000Z";
        empty.messages.push_back(ignored);
        ignored.id = "pending-no-trusted-cache";
        ignored.pending = true;
        empty.messages.push_back(ignored);
        app.requestHistory(empty, "", true);
        app.scheduleHistory();
        peer.expect("ZNC", {"*playback", "PLAY NoCache 0"});
        assert(app.historyPages_.size() == 1 &&
               app.historyPages_.begin()->second.request.direction == HistoryDirection::Latest &&
               app.historyPages_.begin()->second.request.first.time.empty() &&
               app.historyPages_.begin()->second.request.first.id.empty());
    }
    static void historyRenameContinuity() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        const string server = "history-rename";
        auto &source = app.buffer(server, "#old");
        auto &destination = app.buffer(server, "#new");
        const string oldId = source.id, newId = destination.id;
        const auto island = [&](Buffer &b, const string &prefix, const string &day) {
            for (int i = 0; i < 2; ++i) {
                Message message;
                message.id = prefix + std::to_string(i);
                message.time = "2026-11-" + day + "T0" + std::to_string(i) + ":00:00.000Z";
                message.text = "retained island endpoint";
                app.storage_.append(b.id, message);
                b.messages.push_back(*app.storage_.message(b.id, message.id));
                ++app.messageCount_;
            }
            b.historyState.oldest = {b.messages.front().id, b.messages.front().time};
            b.historyState.newest = {b.messages.back().id, b.messages.back().time};
            HistoryGap gap;
            gap.older = b.historyState.oldest;
            gap.newer = b.historyState.newest;
            b.historyState.gaps.push_back(gap);
            app.storage_.saveHistoryState(b);
        };
        island(source, "source-", "01");
        island(destination, "destination-", "03");
        const auto sourceGap = source.historyState.gaps.front();
        const auto destinationGap = destination.historyState.gaps.front();
        auto &session = app.historySessions_[server];
        session.visible = {oldId};
        session.background = {oldId};
        session.seeds = {oldId};
        session.refused.insert(oldId);
        Application::HistoryPage retry;
        retry.server = server;
        retry.buffer = oldId;
        retry.request.target = "#old";
        session.retries.push_back(retry);
        app.renameBuffer(oldId, "#new");
        assert(!app.model.buffers.contains(oldId));
        assert(session.visible.front() == newId && session.background.front() == newId &&
               session.seeds.front() == newId && session.refused.contains(newId) &&
               !session.refused.contains(oldId));
        assert(session.retries.front().buffer == newId &&
               session.retries.front().request.target == "#new");
        auto &merged = app.model.buffers.at(newId);
        assert(merged.historyState.oldest.id == "source-0" &&
               merged.historyState.newest.id == "destination-1" &&
               merged.historyState.gaps.size() == 3);
        assert(std::any_of(
            merged.historyState.gaps.begin(), merged.historyState.gaps.end(), [](const auto &gap) {
                return gap.older.id == "source-1" && gap.older.time == "2026-11-01T01:00:00.000Z" &&
                       gap.newer.id == "destination-0" &&
                       gap.newer.time == "2026-11-03T00:00:00.000Z";
            }));
        for (const auto &original : {sourceGap, destinationGap})
            assert(std::any_of(merged.historyState.gaps.begin(), merged.historyState.gaps.end(),
                               [&](const auto &gap) {
                                   return gap.id == original.id && gap.older == original.older &&
                                          gap.newer == original.newer;
                               }));
        const auto expectedGaps = merged.historyState.gaps;
        Buffer canonical = merged;
        canonical.historyState = {};
        app.storage_.loadHistoryState(canonical);
        assert(canonical.historyState.oldest == merged.historyState.oldest &&
               canonical.historyState.newest == merged.historyState.newest &&
               canonical.historyState.gaps.size() == merged.historyState.gaps.size());
        // A later overlapping page must not overwrite the destination's unioned gaps
        // with the old source's pre-rename in-memory metadata.
        Application::HistoryPage page;
        page.server = server;
        page.buffer = newId;
        page.request.target = "#new";
        page.request.direction = HistoryDirection::Latest;
        Event overlap;
        overlap.type = "message";
        overlap.server = server;
        overlap.target = "#new";
        overlap.id = "destination-1";
        overlap.time = "2026-11-03T01:00:00.000Z";
        overlap.text = "retained island endpoint";
        overlap.history = true;
        page.events.push_back(overlap);
        Event end;
        end.tags = {{"direction", "latest"},       {"count", "1"},
                    {"oldest-id", overlap.id},     {"newest-id", overlap.id},
                    {"oldest-time", overlap.time}, {"newest-time", overlap.time}};
        app.applyHistoryPage(page, end);
        app.storage_.loadHistoryState(canonical);
        assert(merged.historyState.gaps.size() == 3 && canonical.historyState.gaps.size() == 3);
        for (const auto &gap : expectedGaps) {
            assert(std::any_of(merged.historyState.gaps.begin(), merged.historyState.gaps.end(),
                               [&](const auto &saved) {
                                   return saved.id == gap.id && saved.older == gap.older &&
                                          saved.newer == gap.newer;
                               }));
            assert(std::any_of(canonical.historyState.gaps.begin(),
                               canonical.historyState.gaps.end(), [&](const auto &saved) {
                                   return saved.id == gap.id && saved.older == gap.older &&
                                          saved.newer == gap.newer;
                               }));
        }
    }
    static void historyMutationTargetsAreNotPageCoverage() {
        for (const string kind : {"reaction", "redact"})
            for (const bool context : {false, true}) {
                Application app;
                app.model = Model{};
                app.model.settings.retentionDays = 0;
                app.storage_.prune(app.model.settings);
                auto &room = app.buffer("mutation-coverage-" + kind + (context ? "-context" : ""),
                                        "Peer", "query");
                Message prior;
                prior.id = "protocol-old";
                prior.nick = "Other";
                prior.text = "original retained boundary";
                prior.time = "2026-11-01T00:00:00.000Z";
                prior.timestamp = 1793491200;
                prior.history = true;
                app.storage_.append(room.id, prior);
                room.messages.push_back(*app.storage_.message(room.id, prior.id));
                app.messageCount_ = 1;
                room.historyState.oldest = room.historyState.newest = {prior.id, prior.time};
                app.storage_.saveHistoryState(room);
                Application::HistoryPage page;
                page.server = room.server;
                page.buffer = room.id;
                page.request.target = room.target;
                page.request.direction = HistoryDirection::Latest;
                Event mutation;
                mutation.type = kind;
                mutation.server = room.server;
                mutation.target = room.target;
                mutation.nick = "Reactor";
                mutation.id = prior.id; // Mutation target, not this wire event's identity.
                mutation.tags["msgid"] = kind + "-wire-event";
                mutation.time = "2026-11-02T00:00:00.000Z";
                mutation.history = true;
                mutation.text = kind == "reaction" ? "+1" : "removed";
                if (context)
                    mutation.tags["draft/chathistory-context"] = "1";
                page.events.push_back(mutation);
                Event newest;
                newest.type = "message";
                newest.server = room.server;
                newest.target = room.target;
                newest.nick = "Other";
                newest.id = "new-primary";
                newest.tags["msgid"] = newest.id;
                newest.time = "2026-11-02T01:00:00.000Z";
                newest.text = "new primary page";
                newest.history = true;
                page.events.push_back(newest);
                const string wireEdge = context ? newest.id : mutation.tags.at("msgid");
                Event end;
                end.tags = {{"direction", "latest"},
                            {"count", context ? "1" : "2"},
                            {"oldest-id", wireEdge},
                            {"oldest-time", context ? newest.time : mutation.time},
                            {"newest-id", newest.id},
                            {"newest-time", newest.time}};
                app.applyHistoryPage(page, end);
                assert(room.historyState.gaps.size() == 1);
                const auto gap = room.historyState.gaps.front();
                assert(gap.id > 0 && gap.older.id == prior.id && gap.older.time == prior.time &&
                       gap.newer.id == newest.id && gap.newer.time == newest.time);
                assert(room.historyState.newest == (HistoryCursor{newest.id, newest.time}) &&
                       gap.newer.id != mutation.tags.at("msgid") &&
                       !app.storage_.message(room.id, mutation.tags.at("msgid")));
                const auto assertMutation = [&] {
                    const auto durable = app.storage_.message(room.id, prior.id);
                    const auto *loaded = sourceMessage(app.model, room.id, prior.id);
                    assert(durable);
                    if (kind == "redact") {
                        assert(durable->deleted && durable->text.empty());
                        const auto retained =
                            std::find_if(room.messages.begin(), room.messages.end(),
                                         [&](const auto &row) { return row.id == prior.id; });
                        assert(retained != room.messages.end() && retained->deleted &&
                               retained->text.empty() && !loaded);
                    } else {
                        assert(loaded && loaded->reactions.at("+1") == vector<string>{"Reactor"} &&
                               durable->reactions.at("+1") == vector<string>{"Reactor"});
                    }
                };
                assertMutation();
                Buffer restored = room;
                restored.historyState = {};
                app.storage_.loadHistoryState(restored);
                assert(restored.historyState.gaps.size() == 1 &&
                       restored.historyState.gaps.front().id == gap.id &&
                       restored.historyState.gaps.front().older == gap.older &&
                       restored.historyState.gaps.front().newer == gap.newer);
                // Actual replay of the old boundary row, unlike a mutation that
                // merely targets it, can close the selected directional gap.
                Application::HistoryPage fill;
                fill.server = room.server;
                fill.buffer = room.id;
                fill.gapId = gap.id;
                fill.request.target = room.target;
                fill.request.direction = HistoryDirection::Before;
                fill.request.first = gap.newer;
                Event replay;
                replay.type = "message";
                replay.server = room.server;
                replay.target = room.target;
                replay.id = prior.id;
                replay.tags["msgid"] = prior.id;
                replay.nick = prior.nick;
                replay.text = prior.text;
                replay.time = prior.time;
                replay.timestamp = prior.timestamp;
                replay.history = true;
                fill.events.push_back(replay);
                end.tags = {{"direction", "before"},     {"count", "1"},
                            {"oldest-id", prior.id},     {"newest-id", prior.id},
                            {"oldest-time", prior.time}, {"newest-time", prior.time}};
                app.applyHistoryPage(fill, end);
                assert(room.historyState.gaps.empty());
                app.storage_.loadHistoryState(restored);
                assert(restored.historyState.gaps.empty());
                assertMutation(); // Replaying history never undoes the mutation.
            }
    }
    static void latestGapCanonicalPrimaryOverlap() {
        for (const bool contextOnly : {false, true}) {
            Application app;
            app.model = Model{};
            app.model.settings.retentionDays = 0;
            app.storage_.prune(app.model.settings);
            auto &room = app.buffer(contextOnly ? "latest-context-not-proof"
                                                : "latest-timestamp-canonical-proof",
                                    "Peer", "query");
            Message prior;
            prior.id = contextOnly ? "protocol-context" : "local:timestamp-protocol";
            prior.nick = "Other";
            prior.text = "original timestamp-only message";
            prior.time = "2026-11-01T00:00:00.000Z";
            prior.timestamp = 1793491200;
            prior.history = true;
            app.storage_.append(room.id, prior);
            room.messages.push_back(*app.storage_.message(room.id, prior.id));
            app.messageCount_ = 1;
            room.historyState.oldest =
                room.historyState.newest = {contextOnly ? prior.id : string{}, prior.time};
            app.storage_.saveHistoryState(room);
            Application::HistoryPage page;
            page.server = room.server;
            page.buffer = room.id;
            page.request.target = room.target;
            page.request.direction = HistoryDirection::Latest;
            Event replay;
            replay.type = "message";
            replay.server = room.server;
            replay.target = room.target;
            replay.nick = prior.nick;
            replay.text = prior.text;
            replay.time = prior.time;
            replay.timestamp = prior.timestamp;
            replay.id = contextOnly ? prior.id : string{}; // No wire msgid on primary replay.
            replay.history = true;
            if (contextOnly)
                replay.tags["draft/chathistory-context"] = "1";
            page.events.push_back(replay);
            Event primary = replay;
            primary.id = "new-primary";
            primary.text = "new primary page";
            primary.time = "2026-11-02T00:00:00.000Z";
            primary.timestamp = 1793577600;
            primary.tags.clear();
            page.events.push_back(primary);
            Event end;
            end.tags = {{"direction", "latest"},
                        {"count", contextOnly ? "1" : "2"},
                        {"oldest-id", contextOnly ? primary.id : string{}},
                        {"oldest-time", contextOnly ? primary.time : prior.time},
                        {"newest-id", primary.id},
                        {"newest-time", primary.time}};
            app.applyHistoryPage(page, end);
            assert(room.messages.size() == 2 && app.storage_.history(room.id, -1).size() == 2);
            assert(std::count_if(room.messages.begin(), room.messages.end(),
                                 [&](const auto &row) { return row.id == prior.id; }) == 1);
            Buffer restored = room;
            restored.historyState = {};
            app.storage_.loadHistoryState(restored);
            assert(room.historyState.gaps.size() == (contextOnly ? 1u : 0u) &&
                   restored.historyState.gaps.size() == room.historyState.gaps.size());
            if (contextOnly) {
                const auto &gap = room.historyState.gaps.front();
                assert(gap.older.id == prior.id && gap.older.time == prior.time &&
                       gap.newer.id == primary.id &&
                       restored.historyState.gaps.front().id == gap.id);
            }
        }
    }
    static void latestGapUsesContentBoundary() {
        for (const bool includesProtocolBoundary : {false, true}) {
            Application app;
            app.model = Model{};
            app.model.settings.retentionDays = 0;
            app.storage_.prune(app.model.settings);
            auto &room = app.buffer(includesProtocolBoundary ? "latest-protocol-overlap"
                                                             : "latest-protocol-gap",
                                    "#room");
            const auto retain = [&](const string &id, const string &time, bool presence) {
                Message row;
                row.id = id;
                row.time = time;
                row.timestamp = irc::parseTimestampParts(time)->seconds;
                row.text = presence ? "own JOIN" : "cached chat";
                row.presence = row.own = presence;
                app.storage_.append(room.id, row);
                room.messages.push_back(*app.storage_.message(room.id, id));
                ++app.messageCount_;
            };
            retain("protocol-join", "2026-11-01T02:00:00.000Z", true);
            room.historyState.oldest =
                room.historyState.newest = {"protocol-join", "2026-11-01T02:00:00.000Z"};
            app.storage_.saveHistoryState(room);
            retain("later-cached-chat", "2026-11-01T01:00:00.000Z", false);
            retain("new-live-join", "2026-11-02T04:00:00.000Z", true);
            Application::HistoryPage page;
            page.server = room.server;
            page.buffer = room.id;
            page.request.target = room.target;
            page.request.direction = HistoryDirection::Latest;
            const auto primary = [&](const string &id, const string &time, bool join) {
                Event row;
                row.type = join ? "join" : "message";
                row.server = room.server;
                row.target = room.target;
                row.nick = join ? "Me" : "Other";
                row.id = id;
                row.time = time;
                row.text = join ? "" : "offline chat";
                row.history = true;
                row.own = join;
                page.events.push_back(std::move(row));
            };
            if (includesProtocolBoundary)
                primary("protocol-join", "2026-11-01T02:00:00.000Z", true);
            primary("offline-chat", "2026-11-02T02:00:00.000Z", false);
            primary("offline-action", "2026-11-02T03:00:00.000Z", false);
            page.events.back().type = "action";
            primary("historical-join", "2026-11-02T03:30:00.000Z", true);
            primary("new-live-join", "2026-11-02T04:00:00.000Z", true);
            Event end;
            end.tags = {{"direction", "latest"},
                        {"count", includesProtocolBoundary ? "5" : "4"},
                        {"oldest-id", page.events.front().id},
                        {"oldest-time", page.events.front().time},
                        {"newest-id", "new-live-join"},
                        {"newest-time", "2026-11-02T04:00:00.000Z"}};
            app.applyHistoryPage(page, end);
            Buffer restored = room;
            restored.historyState = {};
            app.storage_.loadHistoryState(restored);
            assert(room.historyState.gaps.size() == 1 && restored.historyState.gaps.size() == 1);
            const auto &gap = room.historyState.gaps.front();
            assert(gap.id > 0 && gap.older.id == "later-cached-chat" &&
                   gap.older.time == "2026-11-01T01:00:00.000Z" && gap.newer.id == "offline-chat" &&
                   restored.historyState.gaps.front().id == gap.id);
            assert(room.historyState.newest.id == "offline-action");
            assert(!app.storage_.message(room.id, "historical-join"));
            const auto action = app.storage_.message(room.id, "offline-action");
            assert(action && action->action && !action->presence);
            assert(app.storage_.message(room.id, "new-live-join"));
        }
    }
    static void presenceOnlyLatestFindsContentSeam() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("presence-only-latest", "#room");
        app.model.activeBuffer = room.id;
        auto &session = app.historySessions_[room.server];
        Message cached;
        cached.id = "presence-latest-A";
        cached.time = "2026-11-01T00:00:00.000Z";
        cached.text = "cached content";
        app.storage_.append(room.id, cached);
        room.messages.push_back(*app.storage_.message(room.id, cached.id));
        app.messageCount_ = 1;
        room.historyState.oldest = room.historyState.newest = {cached.id, cached.time};
        room.historyState.beginning = true;
        room.historyState.gaps.push_back({0,
                                          {"older-G1-A", "2026-10-01T00:00:00.000Z"},
                                          {"older-G1-Z", "2026-10-02T00:00:00.000Z"},
                                          false});
        app.storage_.saveHistoryState(room);
        const auto olderGap = room.historyState.gaps.front();
        room.joined = true;
        room.topic = "live topic";
        Nick member;
        member.name = "Me";
        room.nicks.push_back(member);
        app.model.networks[room.server].nick = "Me";
        for (const bool standalone : {false, true})
            for (const string type : {"join", "part", "quit", "nick", "away", "kick", "mode",
                                      "topic", "account", "chghost"}) {
                Event presence;
                presence.type = type;
                presence.server = room.server;
                presence.target = room.target;
                presence.nick = "Me";
                presence.own = presence.history = true;
                presence.id = "legacy-" + type;
                presence.text = "historical state must not replace live state";
                if (standalone)
                    presence.tags["history-standalone"] = "1";
                app.reduce(presence);
                assert(room.joined && room.topic == "live topic" && room.nicks.size() == 1 &&
                       room.nicks.front().name == "Me" && !room.nicks.front().away &&
                       room.messages.size() == 1 && app.model.networks[room.server].nick == "Me");
                assert(!app.storage_.message(room.id, presence.id));
            }
        Application::HistoryPage page;
        page.server = room.server;
        page.buffer = room.id;
        page.request.direction = HistoryDirection::Latest;
        Event end;
        const auto complete = [&] {
            const auto &first = page.events.front();
            const auto &last = page.events.back();
            end.tags = {{"count", std::to_string(page.events.size())},
                        {"limit", "50"},
                        {"oldest-id", first.id},
                        {"oldest-time", first.time},
                        {"newest-id", last.id},
                        {"newest-time", last.time}};
            const bool progressed = app.applyHistoryPage(page, end);
            app.finishHistoryPage(std::move(page), end, true, progressed);
        };
        for (int batch = 0; batch < 5; ++batch) {
            for (int row = 0; row < 50; ++row) {
                Event presence;
                presence.type = "join";
                presence.server = room.server;
                presence.target = room.target;
                presence.nick = "Other";
                presence.id =
                    "latest-presence-" + std::to_string(batch) + "-" + std::to_string(row);
                presence.time = "2026-11-02T0" + std::to_string(9 - batch) + ":00:00.000Z";
                presence.history = true;
                page.events.push_back(std::move(presence));
            }
            const auto wire = page.events.front().id;
            complete();
            assert(session.retries.size() == 1 && room.historyState.gaps.size() == 1 &&
                   room.historyState.gaps.front().id == olderGap.id &&
                   room.historyState.newest.id == cached.id && room.messages.size() == 1 &&
                   room.historyState.beginning);
            page = std::move(session.retries.front());
            session.retries.pop_front();
            assert(page.latestSeam && page.request.first.id == wire && !page.gapId);
        }
        Event content;
        content.type = "action";
        content.id = "presence-latest-Z";
        content.server = room.server;
        content.target = room.target;
        content.nick = "Other";
        content.text = "waves";
        content.time = "2026-11-02T00:00:00.000Z";
        content.history = true;
        page.events = {content};
        complete();
        assert(room.historyState.gaps.size() == 2 && session.retries.size() == 1);
        const auto seamGap = room.historyState.gaps.back();
        assert(seamGap.older.id == cached.id && seamGap.newer.id == content.id &&
               room.historyState.gaps.front().id == olderGap.id &&
               session.retries.front().gapId == seamGap.id);
        Storage restarted;
        Buffer restored = room;
        restored.historyState = {};
        restarted.loadHistoryState(restored);
        assert(restored.historyState.gaps.size() == 2 &&
               restored.historyState.gaps.back().id == seamGap.id &&
               restored.historyState.gaps.back().older.id == cached.id &&
               restored.historyState.gaps.back().newer.id == content.id);
        page = std::move(session.retries.front());
        session.retries.pop_front();
        content.type = "message";
        content.id = cached.id;
        content.text = cached.text;
        content.time = cached.time;
        page.events = {content};
        complete();
        assert(room.historyState.gaps.size() == 1 &&
               room.historyState.gaps.front().id == olderGap.id && session.retries.size() == 1 &&
               room.messages.size() == 2 && room.messages.back().action);
        page = std::move(session.retries.front());
        session.retries.pop_front();
        assert(page.gapId == olderGap.id && page.request.first.id == olderGap.newer.id &&
               page.gapBoundary == olderGap.newer);
        page.events.clear();
        end.tags = {{"count", "0"}, {"limit", "50"}, {"end", "1"}};
        const bool progressed = app.applyHistoryPage(page, end);
        app.finishHistoryPage(std::move(page), end, true, progressed);
        assert(session.retries.empty() && room.historyState.gaps.size() == 1 &&
               room.historyState.gaps.front().unavailable);
        room.historyState.gaps.clear();
        room.historyState.beginning = false;
        app.storage_.saveHistoryState(room);
        // Ordinary older-history demand skips raw presence pages too, but
        // stops after its first content page without opening a LATEST seam.
        page = {};
        page.server = room.server;
        page.buffer = room.id;
        page.request.direction = HistoryDirection::Before;
        page.request.first = {cached.id, cached.time};
        for (int batch = 0; batch < 4; ++batch) {
            for (int row = 0; row < 50; ++row) {
                Event presence;
                presence.type = "part";
                presence.server = room.server;
                presence.target = room.target;
                presence.nick = "Other";
                presence.id = "older-presence-" + std::to_string(batch) + "-" + std::to_string(row);
                presence.time = "2026-10-31T0" + std::to_string(9 - batch) + ":00:00.000Z";
                presence.history = true;
                page.events.push_back(std::move(presence));
            }
            const auto wire = page.events.front().id;
            complete();
            assert(session.retries.size() == 1 && room.historyState.gaps.empty() &&
                   room.historyState.oldest.id == cached.id && room.messages.size() == 2);
            page = std::move(session.retries.front());
            session.retries.pop_front();
            assert(!page.latestSeam && !page.gapId && page.request.first.id == wire);
        }
        content.id = "ordinary-older-content";
        content.text = "older content after presence";
        content.time = "2026-10-30T00:00:00.000Z";
        page.events = {content};
        complete();
        assert(room.historyState.oldest.id == content.id &&
               room.historyState.newest.id == "presence-latest-Z" &&
               room.historyState.gaps.empty() && session.retries.empty() &&
               room.messages.size() == 3 && !room.historyState.beginning);
    }
    static void prunedHistoryCannotReproveEndpoints() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("pruned-history-proof", "Peer", "query");
        Message old;
        old.id = "pruned-but-visible";
        old.time = "1970-01-02T00:00:00.000Z";
        old.timestamp = 86400;
        old.text = "retained in RAM after pruning";
        app.storage_.append(room.id, old);
        room.messages.push_back(*app.storage_.message(room.id, old.id));
        assert(room.messages.front().storageSequence > 0);
        const auto prunedSequence = room.messages.front().storageSequence;
        app.messageCount_ = 1;
        room.historyState.oldest = room.historyState.newest = {old.id, old.time};
        room.historyState.beginning = true;
        app.storage_.saveHistoryState(room);
        auto retention = app.model.settings;
        retention.retentionDays = 1;
        app.storage_.prune(retention);
        assert(!app.storage_.message(room.id, old.id));
        app.storage_.loadHistoryState(room);
        assert(room.messages.size() == 1 && room.historyState.oldest.id.empty() &&
               room.historyState.newest.id.empty() && !room.historyState.beginning);
        Application::HistoryPage page;
        page.server = room.server;
        page.buffer = room.id;
        page.request.target = room.target;
        page.request.direction = HistoryDirection::Latest;
        Event end;
        end.tags = {{"direction", "latest"}, {"count", "0"}, {"limit", "50"}};
        app.applyHistoryPage(page, end);
        Buffer restored = room;
        restored.historyState = {};
        app.storage_.loadHistoryState(restored);
        for (const auto *state : {&room.historyState, &restored.historyState})
            assert(state->oldest.id.empty() && state->oldest.time.empty() &&
                   state->newest.id.empty() && state->newest.time.empty() && state->gaps.empty() &&
                   !state->beginning);
        app.storage_.prune(app.model.settings);
        assert(!app.storage_.message(room.id, old.id)); // Empty pages cannot resurrect RAM.
        Event returned;
        returned.type = "message";
        returned.server = room.server;
        returned.target = room.target;
        returned.id = old.id;
        returned.nick = "Other";
        returned.text = old.text;
        returned.time = old.time;
        returned.timestamp = old.timestamp;
        returned.history = true;
        completeOwnedHistory(app, room, returned, "pruned-row-owned-around");
        const auto rematerialized = app.storage_.message(room.id, old.id);
        assert(rematerialized && room.messages.size() == 1);
        const auto &loaded = room.messages.front();
        assert(loaded.id == old.id && rematerialized->id == old.id && loaded.time == old.time &&
               rematerialized->time == old.time && loaded.timestamp == old.timestamp &&
               rematerialized->timestamp == old.timestamp && loaded.text == old.text &&
               rematerialized->text == old.text);
        assert(loaded.storageSequence > 0 && loaded.storageSequence != prunedSequence &&
               loaded.historyOrder >= 0 &&
               loaded.storageSequence == rematerialized->storageSequence &&
               loaded.historyOrder == rematerialized->historyOrder);
    }
    static void sparseAroundRollbackPreservesLoadedWindow() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("sparse-around-rollback", "Peer", "query");
        for (int i = 0; i < 12; ++i) {
            Message row;
            row.id = "sparse-" + std::to_string(i);
            row.text = "original text " + std::to_string(i);
            row.time =
                "2026-11-01T" + string(i < 10 ? "0" : "") + std::to_string(i) + ":00:00.000Z";
            app.storage_.append(room.id, row);
        }
        const vector<string> originalIds{"sparse-1", "sparse-5", "sparse-9"};
        for (const auto &id : originalIds) {
            room.sourceMessageIndex[id] = room.messages.size();
            room.messages.push_back(*app.storage_.message(room.id, id));
        }
        app.messageCount_ = room.messages.size();
        app.model.activeBuffer = room.id;
        app.model.pendingSourceJump = {77, room.id, "sparse-5"};
        const auto anchor = app.model.pendingSourceJump;
        sqlite3 *fault = nullptr;
        const auto database =
            std::filesystem::path(std::getenv("XDG_DATA_HOME")) / "blastirc/state.sqlite3";
        assert(sqlite3_open(database.c_str(), &fault) == SQLITE_OK);
        assert(sqlite3_exec(fault,
                            "CREATE TRIGGER reject_sparse_around BEFORE INSERT ON messages "
                            "WHEN NEW.id='sparse-failure' BEGIN "
                            "SELECT RAISE(ABORT,'sparse around rejected'); END;",
                            nullptr, nullptr, nullptr) == SQLITE_OK);
        Application::HistoryPage page;
        page.server = room.server;
        page.buffer = room.id;
        page.request.target = room.target;
        page.request.direction = HistoryDirection::Around;
        for (const auto &id : {"sparse-5", "sparse-new", "sparse-failure"}) {
            Event row;
            row.type = id == string("sparse-5") ? "reaction" : "message";
            row.server = room.server;
            row.target = room.target;
            row.id = id;
            row.nick = "Other";
            row.text = id == string("sparse-5") ? "+1" : "page change must roll back";
            row.time =
                id == string("sparse-5") ? "2026-11-01T05:00:00.000Z" : "2026-11-01T06:00:00.000Z";
            row.history = true;
            page.events.push_back(std::move(row));
        }
        Event end;
        end.tags = {{"direction", "around"},         {"count", "3"},
                    {"oldest-id", "sparse-5"},       {"oldest-time", "2026-11-01T05:00:00.000Z"},
                    {"newest-id", "sparse-failure"}, {"newest-time", "2026-11-01T06:00:00.000Z"}};
        bool failed = false;
        try {
            app.applyHistoryPage(page, end);
        } catch (const std::exception &) {
            failed = true;
        }
        assert(failed && room.messages.size() == originalIds.size() &&
               app.messageCount_ == originalIds.size());
        for (size_t i = 0; i < originalIds.size(); ++i) {
            assert(room.messages[i].id == originalIds[i]);
            assert(room.messages[i].text == app.storage_.message(room.id, originalIds[i])->text);
            assert(room.messages[i].reactions.empty() &&
                   app.storage_.message(room.id, originalIds[i])->reactions.empty());
            const auto *resolved = sourceMessage(app.model, room.id, originalIds[i]);
            assert(resolved && resolved->id == originalIds[i]);
        }
        assert(app.model.activeBuffer == room.id &&
               app.model.pendingSourceJump.revision == anchor.revision &&
               app.model.pendingSourceJump.buffer == anchor.buffer &&
               app.model.pendingSourceJump.message == anchor.message);
        assert(!app.storage_.message(room.id, "sparse-new") &&
               !app.storage_.message(room.id, "sparse-failure"));
        assert(app.storage_.message(room.id, "sparse-5")->text == "original text 5");
        assert(sqlite3_exec(fault, "DROP TRIGGER reject_sparse_around", nullptr, nullptr,
                            nullptr) == SQLITE_OK);
        sqlite3_close(fault);
    }
    static Event tiedHistoryRow(const Buffer &room, const string &id) {
        Event row;
        row.type = "message";
        row.server = room.server;
        row.target = room.target;
        row.nick = "Other";
        row.id = id;
        row.tags["msgid"] = id;
        row.text = "same-time wire row " + id;
        row.time = "2026-11-01T00:00:00.123456789Z";
        row.timestamp = 1793491200;
        row.history = true;
        return row;
    }
    template <class Rows>
    static void assertHistoryIds(const Rows &rows, const vector<string> &expected) {
        assert(rows.size() == expected.size());
        for (size_t i = 0; i < expected.size(); ++i)
            assert(rows[i].id == expected[i]);
    }
    static void completeTiedHistory(Application &app, Buffer &room, const vector<Event> &rows,
                                    HistoryDirection direction, const string &owner,
                                    HistoryCursor first = {}) {
        Application::HistoryPage page;
        page.server = room.server;
        page.buffer = room.id;
        page.session = app.model.networks[room.server].sessionGeneration;
        page.request.target = room.target;
        page.request.requestId = owner;
        page.request.direction = direction;
        page.request.first = std::move(first);
        app.historyPages_[owner] = std::move(page);
        app.activeHistory_[owner] = room.id;
        vector<string> before;
        map<string, std::pair<int64_t, int64_t>> identities;
        for (const auto &row : room.messages) {
            before.push_back(row.id);
            identities.emplace(row.id, std::pair{row.storageSequence, row.historyOrder});
        }
        const auto count = app.messageCount_;
        const auto oldest = room.historyState.oldest;
        const auto newest = room.historyState.newest;
        vector<string> primary;
        for (auto row : rows) {
            if (!row.tags.contains("draft/chathistory-context"))
                primary.push_back(row.id);
            row.tags["history-owner"] = owner;
            app.reduce(row);
            // Even a complete-looking stream is invisible until its owning end.
            assertHistoryIds(room.messages, before);
            assert(app.messageCount_ == count && room.historyState.oldest == oldest &&
                   room.historyState.newest == newest);
            for (const auto &loaded : room.messages) {
                const auto durable = app.storage_.message(room.id, loaded.id);
                const auto identity = identities.at(loaded.id);
                assert(loaded.storageSequence == identity.first &&
                       loaded.historyOrder == identity.second);
                if (identity.first > 0)
                    assert(durable && durable->storageSequence == identity.first &&
                           durable->historyOrder == identity.second);
                else
                    assert(!durable);
            }
            for (const auto &incoming : rows)
                if (!identities.contains(incoming.id))
                    assert(!app.storage_.message(room.id, incoming.id));
        }
        assert(!primary.empty());
        Event end;
        end.type = "history_end";
        end.server = room.server;
        end.target = room.target;
        end.label = owner;
        end.tags = {{"history-owner", owner},
                    {"direction", direction == HistoryDirection::Before   ? "before"
                                  : direction == HistoryDirection::Around ? "around"
                                                                          : "latest"},
                    {"count", std::to_string(primary.size())},
                    {"oldest-id", primary.front()},
                    {"newest-id", primary.back()},
                    {"oldest-time", rows.front().time},
                    {"newest-time", rows.back().time}};
        app.reduce(end);
        assert(!app.historyPages_.contains(owner));
    }
    static void previewCatchupProvenance() {
        Application app;
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("preview-history", "#room");
        room.readMarker = "2026-11-01T00:00:00Z";
        const auto make = [&](std::string id, std::string time, std::string type, bool history) {
            Event row;
            row.server = room.server;
            row.target = room.target;
            row.nick = "Peer";
            row.text = id;
            row.id = std::move(id);
            row.type = std::move(type);
            row.time = std::move(time);
            row.timestamp = irc::parseTimestampParts(row.time)->seconds;
            row.history = history;
            return row;
        };
        auto live = make("live", "2026-11-01T00:00:01Z", "message", false);
        app.reduce(live);
        Application::HistoryPage page;
        page.server = room.server;
        page.buffer = room.id;
        page.request.target = room.target;
        page.request.initial = true;
        page.request.direction = HistoryDirection::Latest;
        page.events = {make("read", room.readMarker, "message", true),
                       make("caught-up", "2026-11-01T00:00:02Z", "message", true),
                       make("notice", "2026-11-01T00:00:03Z", "notice", true),
                       make("action", "2026-11-01T00:00:04Z", "action", true),
                       make("notice-action", "2026-11-01T00:00:05Z", "action", true),
                       make("context", "2026-11-01T00:00:06Z", "message", true)};
        page.events[4].tags["command"] = "NOTICE";
        page.events[5].tags["draft/chathistory-context"] = "1";
        Event end;
        end.tags = {{"direction", "latest"}, {"count", "5"}};
        app.applyHistoryPage(page, end);
        page.request.initial = false;
        page.request.direction = HistoryDirection::Before;
        page.events = {make("scrollback", "2026-11-01T00:00:07Z", "message", true)};
        end.tags["count"] = "1";
        app.applyHistoryPage(page, end);
        const auto rows = app.storage_.history(room.id, -1);
        assert(rows.size() == 8);
        for (const auto &row : rows) {
            const bool preview = row.id == "live" || row.id == "caught-up" || row.id == "action";
            assert(row.previewOrigin == (preview ? PreviewOrigin::Chat : PreviewOrigin::Excluded));
        }
    }

    static void startupHistoryEcho() {
        const string config = std::getenv("XDG_CONFIG_HOME");
        const string data = std::getenv("XDG_DATA_HOME");
        const auto home = std::filesystem::path(data) / "startup-history-echo";
        assert(setenv("XDG_CONFIG_HOME", home.c_str(), 1) == 0);
        assert(setenv("XDG_DATA_HOME", home.c_str(), 1) == 0);

        const auto ownRow = [](const Buffer &room) {
            auto row = tiedHistoryRow(room, "");
            row.tags.clear();
            row.nick = "Me";
            row.own = true;
            return row;
        };
        const string roomId = "startup-echo/#room";
        Event cached;
        string cachedId, newId;
        int64_t cachedSequence = 0, newSequence = 0;
        {
            Application app;
            app.model.settings.retentionDays = 0;
            app.storage_.saveSettings(app.model.settings);
            auto &room = app.buffer("startup-echo", "#room");
            cached = ownRow(room);
            cached.text = "already in the cache";
            cached.time = "2026-11-01T00:00:00.923456789Z";
            cached.label = "original-submission";
            completeOwnedHistory(app, room, cached, "initial-history");
            assert(room.messages.size() == 1);
            cachedId = room.messages.front().id;
            cachedSequence = room.messages.front().storageSequence;
            assert(cachedId.starts_with("local:") && cachedSequence > 0);
        }

        for (const string owner : {"startup-history-1", "startup-history-2"}) {
            Application app;
            auto &room = app.model.buffers.at(roomId);
            if (newId.empty())
                assertHistoryIds(room.messages, {cachedId});
            else
                assertHistoryIds(room.messages, {newId, cachedId});
            auto unseen = ownRow(room);
            unseen.text = "previously missing from the cache";
            auto replay = cached;
            // Neither wire message had a label of its own; both inherit the request label.
            unseen.label = replay.label = owner;
            completeTiedHistory(app, room, {unseen, replay}, HistoryDirection::Latest, owner);
            assert(room.messages.size() == 2);
            if (newId.empty()) {
                newId = room.messages.front().id;
                newSequence = room.messages.front().storageSequence;
                assert(newId.starts_with("local:") && newId != cachedId && newSequence > 0 &&
                       newSequence != cachedSequence);
            }
            const auto checkRows = [&](const auto &rows) {
                assertHistoryIds(rows, {newId, cachedId});
                assert(rows[0].text == unseen.text && rows[0].time == unseen.time &&
                       rows[0].label.empty() && rows[0].storageSequence == newSequence);
                assert(rows[1].text == cached.text && rows[1].time == cached.time &&
                       rows[1].label == cached.label && rows[1].storageSequence == cachedSequence);
                for (const auto &row : rows)
                    assert(row.own && !row.pending && row.sendStatus == SendStatus::Confirmed);
            };
            checkRows(room.messages);
            Storage reopened;
            checkRows(reopened.history(room.id, -1));
        }

        {
            Application app;
            auto &room = app.buffer("startup-echo", "#replies");
            auto replay = ownRow(room);
            replay.text = "same anonymous reply text";
            replay.reply = "retained-parent";
            Message retained;
            retained.id = "local:unloaded-own";
            retained.nick = replay.nick;
            retained.text = replay.text;
            retained.time = replay.time;
            retained.timestamp = replay.timestamp;
            retained.reply = replay.reply;
            retained.own = true;
            app.storage_.append(room.id, retained, {}, 0, true, &room);
            const auto identity = app.storage_.messagePosition(room.id, retained.id);
            assert(identity && room.messages.empty());

            const string owner = "own-replies-history";
            replay.label = owner;
            auto otherReply = replay;
            otherReply.reply = "different-parent";
            auto firstWire = replay;
            firstWire.text = "same authoritative reply text";
            firstWire.id = firstWire.tags["msgid"] = "wire-first";
            auto secondWire = firstWire;
            secondWire.id = secondWire.tags["msgid"] = "wire-second";
            completeTiedHistory(app, room, {replay, otherReply, firstWire, secondWire},
                                HistoryDirection::Around, owner);
            assert(room.messages.size() == 4 && room.messages[1].id.starts_with("local:") &&
                   room.messages[1].id != retained.id);
            const vector<string> expected{retained.id, room.messages[1].id, firstWire.id,
                                          secondWire.id};
            const auto checkRows = [&](const auto &rows) {
                assertHistoryIds(rows, expected);
                assert(rows[0].storageSequence == identity->first &&
                       rows[0].reply == replay.reply && rows[0].text == replay.text &&
                       rows[0].own && rows[0].sendStatus == SendStatus::Confirmed);
                assert(rows[1].reply == otherReply.reply && rows[1].text == replay.text);
                for (const auto i : {2, 3})
                    assert(rows[i].text == firstWire.text && rows[i].reply == firstWire.reply &&
                           rows[i].time == firstWire.time);
            };
            checkRows(room.messages);
            Storage reopened;
            checkRows(reopened.history(room.id, -1));
        }
        assert(setenv("XDG_CONFIG_HOME", config.c_str(), 1) == 0);
        assert(setenv("XDG_DATA_HOME", data.c_str(), 1) == 0);
    }

    static void idlessReplayReusesUnloadedServerRow() {
        Application app;
        app.model = Model{};
        app.messageCount_ = 0;
        app.activity_.clear();
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("idless-retained-replay", "#room");
        auto replay = tiedHistoryRow(room, "canonical-wire-id");
        replay.reply = "retained-parent";
        Message canonical;
        canonical.id = replay.id;
        canonical.nick = replay.nick;
        canonical.text = replay.text;
        canonical.time = replay.time;
        canonical.timestamp = replay.timestamp;
        canonical.reply = replay.reply;
        canonical.label = "retained-label";
        canonical.mention = true;
        canonical.mentionNick = "EarlierNick";
        canonical.reactions["ok"] = {"Peer"};
        app.storage_.append(room.id, canonical, {}, 0, false, &room);
        const auto identity = app.storage_.messagePosition(room.id, canonical.id);
        assert(identity && room.messages.empty());

        replay.id.clear();
        replay.tags.clear();
        completeOwnedHistory(app, room, replay, "idless-retained-owned");
        assertHistoryIds(room.messages, {canonical.id});
        Storage reopened;
        const auto durable = reopened.history(room.id, -1);
        assertHistoryIds(durable, {canonical.id});
        const Message &loaded = room.messages.front();
        for (const auto *row : {&durable.front(), &loaded})
            assert(row->storageSequence == identity->first && row->reply == canonical.reply &&
                   row->label == canonical.label && row->mention &&
                   row->mentionNick == canonical.mentionNick &&
                   row->reactions == canonical.reactions);
        assert(app.model.effects.empty() && app.activity_.empty() && room.lastChatId.empty());

        auto distinct = replay;
        distinct.id = "distinct-wire-id";
        distinct.tags["msgid"] = distinct.id;
        completeOwnedHistory(app, room, distinct, "distinct-retained-owned");
        assertHistoryIds(room.messages, {distinct.id, canonical.id});
        assertHistoryIds(reopened.history(room.id, -1), {distinct.id, canonical.id});

        auto &ambiguous = app.buffer(room.server, "#ambiguous");
        app.storage_.append(ambiguous.id, canonical, {}, 0, false, &ambiguous);
        canonical.id = distinct.id;
        app.storage_.append(ambiguous.id, canonical, {}, 0, false, &ambiguous);
        replay.target = ambiguous.target;
        completeOwnedHistory(app, ambiguous, replay, "ambiguous-retained-owned");
        const auto peers = reopened.history(ambiguous.id, -1);
        assert(ambiguous.messages.size() == 1 &&
               ambiguous.messages.front().id.starts_with("local:"));
        assert(peers.size() == 3 && reopened.message(ambiguous.id, "canonical-wire-id") &&
               reopened.message(ambiguous.id, distinct.id) &&
               reopened.message(ambiguous.id, ambiguous.messages.front().id));
    }
    static void mixedTimeOwnConfirmation() {
        for (const bool history : {true, false}) {
            Application app;
            app.model = Model{};
            app.messageCount_ = 0;
            app.model.settings.retentionDays = 0;
            app.storage_.prune(app.model.settings);
            auto &room = app.buffer(history ? "mixed-own-page" : "mixed-own-live", "#room");
            app.model.networks[room.server].nick = "Me";
            auto own = tiedHistoryRow(room, "local:mixed-own");
            own.nick = "Me";
            own.own = true;
            own.history = false;
            own.label = "mixed-own-label";
            own.time = "2026-11-01T00:00:31.123456789Z";
            own.timestamp += 31;
            own.tags["pending"] = "1";
            app.reduce(own);
            const auto provisional = room.messages.front();
            auto second = tiedHistoryRow(room, "mixed-32");
            second.time = "2026-11-01T00:00:32.123456789Z";
            second.timestamp += 32;
            auto fourth = tiedHistoryRow(room, "mixed-34");
            fourth.time = "2026-11-01T00:00:34.123456789Z";
            fourth.timestamp += 34;
            own.id = "mixed-own-35";
            own.tags.clear();
            own.time = "2026-11-01T00:00:35.123456789Z";
            own.timestamp += 4;
            own.history = history;
            if (history)
                completeTiedHistory(app, room, {second, fourth, own}, HistoryDirection::Latest,
                                    "mixed-own-owned-page");
            else {
                second.history = fourth.history = false;
                app.reduce(second);
                app.reduce(fourth);
                app.reduce(own);
            }
            const vector<string> expected{second.id, fourth.id, own.id};
            assertHistoryIds(room.messages, expected);
            assertHistoryIds(app.storage_.history(room.id, -1), expected);
            Storage reopened;
            assertHistoryIds(reopened.history(room.id, -1), expected);
            const auto &confirmed = room.messages.back();
            assert(confirmed.time == own.time && confirmed.timestamp == own.timestamp &&
                   confirmed.orderingTimestamp == own.timestamp &&
                   confirmed.label == provisional.label && confirmed.own && !confirmed.pending &&
                   confirmed.sendStatus == SendStatus::Confirmed && confirmed.storageSequence > 0 &&
                   app.messageCount_ == 3);
            for (const auto &row : room.messages) {
                const auto durable = reopened.message(room.id, row.id);
                assert(durable && durable->time == row.time &&
                       durable->timestamp == row.timestamp &&
                       durable->orderingTimestamp == row.orderingTimestamp &&
                       durable->storageSequence == row.storageSequence &&
                       durable->label == row.label && durable->sendStatus == row.sendStatus);
                assert(sourceMessage(app.model, room.id, row.id));
            }
            assert(!sourceMessage(app.model, room.id, provisional.id));
            const auto sequence = confirmed.storageSequence;
            const auto revision = room.messagesRevision;
            own.history = false;
            own.timestamp = second.timestamp;
            own.time = "2026-11-01T00:00:32.123456788Z";
            app.reduce(own);
            const vector<string> nanos{own.id, second.id, fourth.id};
            assertHistoryIds(room.messages, nanos);
            assertHistoryIds(reopened.history(room.id, -1), nanos);
            assert(room.messagesRevision > revision &&
                   room.messages.front().storageSequence == sequence &&
                   room.messages.front().label == provisional.label &&
                   room.messages.front().time == own.time);
            // Same-ID, same-second corrections must relocate by the original nanoseconds.
            own.time = "2026-11-01T00:00:32.123456790Z";
            app.reduce(own);
            const vector<string> corrected{second.id, own.id, fourth.id};
            assertHistoryIds(room.messages, corrected);
            assertHistoryIds(reopened.history(room.id, -1), corrected);
            assert(room.messages[1].storageSequence == sequence);
            sqlite3 *fault = nullptr;
            const auto database =
                std::filesystem::path(std::getenv("XDG_DATA_HOME")) / "blastirc/state.sqlite3";
            assert(sqlite3_open(database.c_str(), &fault) == SQLITE_OK);
            assert(
                sqlite3_exec(fault,
                             "CREATE TRIGGER reject_chronology_move BEFORE INSERT ON "
                             "history_state BEGIN SELECT RAISE(ABORT,'chronology move rejected'); "
                             "END;",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
            Application::HistoryPage page;
            page.server = room.server;
            page.buffer = room.id;
            page.request.target = room.target;
            page.request.direction = HistoryDirection::Around;
            auto moved = own;
            moved.history = true;
            moved.timestamp = fourth.timestamp + 1;
            moved.time = "2026-11-01T00:00:35.123456789Z";
            page.events = {moved};
            Event end;
            end.tags = {{"direction", "around"}, {"count", "1"},
                        {"oldest-id", moved.id}, {"oldest-time", moved.time},
                        {"newest-id", moved.id}, {"newest-time", moved.time}};
            bool failed = false;
            try {
                app.applyHistoryPage(page, end);
            } catch (const std::exception &error) {
                failed = string(error.what()).find("chronology move rejected") != string::npos;
            }
            assert(failed);
            assertHistoryIds(room.messages, corrected);
            assertHistoryIds(reopened.history(room.id, -1), corrected);
            const auto &restored = room.messages[1];
            assert(restored.id == own.id && restored.time == own.time &&
                   restored.timestamp == own.timestamp && restored.storageSequence == sequence &&
                   restored.label == provisional.label && !restored.pending &&
                   restored.sendStatus == SendStatus::Confirmed &&
                   sourceMessage(app.model, room.id, own.id)->time == own.time);
            assert(sqlite3_exec(fault, "DROP TRIGGER reject_chronology_move", nullptr, nullptr,
                                nullptr) == SQLITE_OK);
            sqlite3_close(fault);
        }
    }
    static void lateLiveChronology() {
        Application app;
        app.model = Model{};
        app.messageCount_ = 0;
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("mixed-late-live", "#room");
        auto fifth = tiedHistoryRow(room, "late-35");
        fifth.history = false;
        fifth.time = "2026-11-01T00:00:35.123456789Z";
        fifth.timestamp += 35;
        auto second = fifth;
        second.id = "late-32";
        second.time = "2026-11-01T00:00:32.123456789Z";
        second.timestamp -= 3;
        app.reduce(fifth);
        const auto fifthSequence = room.messages.front().storageSequence;
        app.reduce(second);
        assertHistoryIds(room.messages, {second.id, fifth.id});
        auto fourth = second;
        fourth.id = "late-34";
        fourth.time = "2026-11-01T00:00:34.123456789Z";
        fourth.timestamp += 2;
        fourth.history = true;
        completeTiedHistory(app, room, {fourth}, HistoryDirection::Around, "late-live-page");
        const vector<string> expected{second.id, fourth.id, fifth.id};
        assertHistoryIds(room.messages, expected);
        assertHistoryIds(app.storage_.history(room.id, -1), expected);
        Storage reopened;
        assertHistoryIds(reopened.history(room.id, -1), expected);
        assert(room.messages.back().storageSequence == fifthSequence && app.messageCount_ == 3);
        {
            Application edge;
            edge.model = Model{};
            edge.messageCount_ = 0;
            edge.model.settings.retentionDays = 0;
            auto &rows = edge.buffer("own-retime-cohort", "#room");
            edge.model.networks[rows.server].nick = "Me";
            auto peer = tiedHistoryRow(rows, "peer-cohort-35");
            peer.history = false;
            peer.timestamp += 35;
            peer.time = "2026-11-01T00:00:35Z";
            edge.reduce(peer);
            auto own = peer;
            own.id = "local:own-cohort-32";
            own.nick = "Me";
            own.own = true;
            own.label = "own-cohort-label";
            own.timestamp -= 3;
            own.time = "2026-11-01T00:00:32Z";
            own.tags["pending"] = "1";
            edge.reduce(own);
            assert(rows.messages.front().label == own.label && rows.messages.back().id == peer.id);
            own.id = "own-cohort-35";
            own.timestamp = peer.timestamp;
            own.time = peer.time;
            own.tags.clear();
            edge.reduce(own);
            const vector<string> ordered{peer.id, own.id};
            assertHistoryIds(rows.messages, ordered);
            Storage reopened;
            assertHistoryIds(reopened.history(rows.id, -1), ordered);
        }
        for (const bool saving : {true, false})
            for (const bool positive : {true, false}) {
                Application edge;
                edge.model = Model{};
                edge.messageCount_ = 0;
                edge.savingAllowed_ = saving;
                edge.model.settings.retentionDays = 0;
                const string server =
                    string(positive ? "numeric-own-history" : "untimed-own-history") +
                    (saving ? "-saved" : "-unsaved");
                auto &rows = edge.buffer(server, "#room");
                edge.model.networks[rows.server].nick = "Me";
                auto own = tiedHistoryRow(rows, "local:numeric-own");
                const auto base = own.timestamp;
                own.nick = "Me";
                own.own = true;
                own.history = false;
                own.time.clear();
                own.timestamp += positive ? 31 : 999;
                own.label = "numeric-own-label";
                own.tags["pending"] = "1";
                edge.reduce(own);
                own.id = rows.messages.back().id;
                own.label.clear();
                own.timestamp = positive ? base + 35 : 0;
                own.history = true;
                own.tags.clear();
                edge.reduce(own);
                assert(rows.messages.size() == 1 && !rows.messages.front().history &&
                       rows.messages.front().time.empty() &&
                       rows.messages.front().sendStatus == SendStatus::Confirmed &&
                       rows.messages.front().timestampFromHistory == positive);
                auto earlier = own;
                earlier.id = "numeric-history-32";
                earlier.timestamp = base + 32;
                earlier.nick = "Other";
                earlier.own = false;
                earlier.label.clear();
                edge.reduce(earlier);
                const vector<string> ordered = positive ? vector<string>{earlier.id, own.id}
                                                        : vector<string>{own.id, earlier.id};
                assertHistoryIds(rows.messages, ordered);
                if (saving && positive)
                    assertHistoryIds(edge.storage_.history(rows.id, -1), ordered);
                if (positive) {
                    own.history = false;
                    own.timestamp = 0;
                    edge.reduce(own);
                    assert(rows.messages.back().timestampFromHistory);
                    own.timestamp = base + 35;
                    edge.reduce(own);
                    assert(!rows.messages.back().timestampFromHistory);
                }
            }
        for (const bool missing : {true, false}) {
            Application edge;
            edge.model = Model{};
            edge.messageCount_ = 0;
            edge.savingAllowed_ = false;
            auto &destination = edge.buffer("numeric-rename", "#new");
            auto &source = edge.buffer("numeric-rename", "#old");
            Message retained;
            retained.id = "numeric-rename-own";
            retained.own = true;
            retained.timestamp = missing ? 0 : 35;
            edge.insert(destination, retained, false);
            auto incoming = retained;
            incoming.timestamp = 35;
            incoming.history = true;
            edge.insert(source, incoming, false);
            const string sourceId = source.id;
            edge.renameBuffer(sourceId, destination.target);
            assert(destination.messages.size() == 1 &&
                   destination.messages.front().timestampFromHistory &&
                   !destination.messages.front().history);
            incoming.id = "numeric-rename-earlier";
            incoming.timestamp = 32;
            edge.insert(destination, incoming, false);
            assertHistoryIds(destination.messages, {incoming.id, retained.id});
        }
        for (const bool existingZero : {false, true}) {
            Application edge;
            edge.model = Model{};
            edge.messageCount_ = 0;
            edge.savingAllowed_ = false;
            auto &rows = edge.buffer("untimed-history-zero", "#room");
            Message zero;
            zero.id = "existing-zero";
            zero.history = true;
            if (existingZero)
                edge.insert(rows, zero, false);
            Message live;
            live.id = "untimed-live";
            live.timestamp = 999;
            edge.insert(rows, live, false);
            zero.id = "incoming-zero";
            edge.insert(rows, zero, false);
            if (existingZero)
                assertHistoryIds(rows.messages, {"existing-zero", "incoming-zero", live.id});
            else
                assertHistoryIds(rows.messages, {"incoming-zero", live.id});
        }
        for (const bool untimedFirst : {false, true}) {
            Application edge;
            edge.model = Model{};
            edge.messageCount_ = 0;
            edge.savingAllowed_ = false;
            auto &rows = edge.buffer("untimed-live", "#room");
            auto unknown = [&](const string &id, int64_t clock) {
                Message row;
                row.id = id;
                row.timestamp = clock;
                edge.insert(rows, std::move(row), false);
            };
            auto known = [&](const string &id, int seconds) {
                auto row = tiedHistoryRow(rows, id);
                row.history = false;
                row.timestamp += seconds;
                row.time = "2026-11-01T00:00:" + std::to_string(seconds) + ".123456789Z";
                edge.reduce(row);
            };
            if (untimedFirst) {
                unknown("clock-999", 1793492199);
                known("known-30", 30);
            }
            known("known-35", 35);
            unknown("clock-zero", 0);
            unknown("clock-tail", 1);
            known("known-32", 32);
            known("known-34", 34);
            if (untimedFirst)
                assertHistoryIds(rows.messages, {"clock-999", "known-30", "known-32", "known-34",
                                                 "known-35", "clock-zero", "clock-tail"});
            else
                assertHistoryIds(rows.messages,
                                 {"known-32", "known-34", "known-35", "clock-zero", "clock-tail"});
        }
        for (const bool newlyTimed : {false, true}) {
            Application edge;
            edge.model = Model{};
            edge.messageCount_ = 0;
            edge.savingAllowed_ = false;
            auto &rows = edge.buffer("untimed-own", "#room");
            edge.model.networks[rows.server].nick = "Me";
            auto row = tiedHistoryRow(rows, "known-35");
            row.history = false;
            row.timestamp += 35;
            row.time = "2026-11-01T00:00:35Z";
            auto own = row;
            own.id = "local:untimed-own";
            own.nick = "Me";
            own.own = true;
            own.label = "untimed-own-label";
            own.timestamp -= 3;
            own.time = newlyTimed ? "" : "2026-11-01T00:00:32Z";
            own.tags["pending"] = "1";
            if (!newlyTimed)
                edge.reduce(own);
            if (newlyTimed)
                edge.reduce(row);
            Message placeholder;
            placeholder.id = "untimed-interleaver";
            placeholder.timestamp = row.timestamp + 999;
            edge.insert(rows, placeholder, false);
            if (newlyTimed) {
                edge.reduce(own);
                assert(rows.messages.back().pending && rows.messages.back().label == own.label);
                assert(rows.messages[0].id == row.id && rows.messages[1].id == placeholder.id);
            } else
                edge.reduce(row);
            own.tags.clear();
            own.id = "confirmed-own";
            own.time = newlyTimed ? "2026-11-01T00:00:32Z" : "2026-11-01T00:00:36Z";
            if (!newlyTimed)
                own.timestamp += 4;
            edge.reduce(own);
            if (newlyTimed)
                assertHistoryIds(rows.messages, {own.id, row.id, placeholder.id});
            else
                assertHistoryIds(rows.messages, {placeholder.id, row.id, own.id});
            own.timestamp = row.timestamp;
            own.time = row.time;
            edge.reduce(own);
            if (newlyTimed)
                assertHistoryIds(rows.messages, {own.id, row.id, placeholder.id});
            else
                assertHistoryIds(rows.messages, {placeholder.id, row.id, own.id});
            own.timestamp = row.timestamp - 3;
            own.time = "2026-11-01T00:00:32Z";
            edge.reduce(own);
            if (newlyTimed)
                assertHistoryIds(rows.messages, {own.id, row.id, placeholder.id});
            else
                assertHistoryIds(rows.messages, {placeholder.id, own.id, row.id});
        }
    }
    static void effectiveOrderingChronology() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("effective-ordering-chronology", "#room");
        sqlite3 *fixture = nullptr;
        const auto database =
            std::filesystem::path(std::getenv("XDG_DATA_HOME")) / "blastirc/state.sqlite3";
        assert(sqlite3_open(database.c_str(), &fixture) == SQLITE_OK);
        sqlite3_stmt *displayTimestamp = nullptr;
        assert(sqlite3_prepare_v2(fixture,
                                  "UPDATE messages SET timestamp=? WHERE buffer=? AND id=?", -1,
                                  &displayTimestamp, nullptr) == SQLITE_OK);
        for (const auto &[id, display, ordering] : vector<std::tuple<string, int, int>>{
                 {"effective-35", 31, 35}, {"effective-32", 32, 32}, {"effective-34", 31, 34}}) {
            Message row;
            row.id = id;
            row.nick = "Other";
            row.time = "2026-11-01T00:00:" + std::to_string(display) + ".123456789Z";
            // Seed a legacy durable display/order split: append writes sort_time from
            // timestamp, then change only the display timestamp, leaving sort_time intact.
            row.timestamp = 1793491200 + ordering;
            app.storage_.append(room.id, row);
            assert(sqlite3_bind_int64(displayTimestamp, 1, 1793491200 + display) == SQLITE_OK);
            assert(sqlite3_bind_text(displayTimestamp, 2, room.id.c_str(), -1, SQLITE_TRANSIENT) ==
                   SQLITE_OK);
            assert(sqlite3_bind_text(displayTimestamp, 3, id.c_str(), -1, SQLITE_TRANSIENT) ==
                   SQLITE_OK);
            assert(sqlite3_step(displayTimestamp) == SQLITE_DONE);
            assert(sqlite3_changes(fixture) == 1);
            assert(sqlite3_reset(displayTimestamp) == SQLITE_OK);
            const auto durable = app.storage_.message(room.id, id);
            assert(durable && durable->time == row.time &&
                   durable->timestamp == 1793491200 + display &&
                   durable->orderingTimestamp == 1793491200 + ordering &&
                   durable->storageSequence > 0);
            app.insert(room, *durable, false);
        }
        assert(sqlite3_finalize(displayTimestamp) == SQLITE_OK);
        assert(sqlite3_close(fixture) == SQLITE_OK);
        const vector<string> expected{"effective-32", "effective-34", "effective-35"};
        assertHistoryIds(room.messages, expected);
        assertHistoryIds(app.storage_.history(room.id, -1), expected);
        Storage reopened;
        assertHistoryIds(reopened.history(room.id, -1), expected);
        vector<Event> replay;
        for (const auto &row : room.messages) {
            auto event = tiedHistoryRow(room, row.id);
            event.time = row.time;
            event.timestamp = row.timestamp;
            replay.push_back(std::move(event));
        }
        completeTiedHistory(app, room, replay, HistoryDirection::Around,
                            "effective-ordering-distinct-cohorts");
        assertHistoryIds(room.messages, expected);
        assertHistoryIds(reopened.history(room.id, -1), expected);
        Model restored;
        reopened.load(restored);
        assertHistoryIds(restored.buffers.at(room.id).messages, expected);
        for (const auto &row : room.messages) {
            const auto &restoredRow = *sourceMessage(restored, room.id, row.id);
            assert(restoredRow.time == row.time && restoredRow.timestamp == row.timestamp &&
                   restoredRow.orderingTimestamp == row.orderingTimestamp &&
                   restoredRow.storageSequence == row.storageSequence);
        }
    }
    static void unknownTimeAroundPreservesNativeOrder() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("unknown-time-around-order", "#room");
        auto first = tiedHistoryRow(room, "z-original");
        auto last = tiedHistoryRow(room, "a-original");
        first.time = last.time = "2026-11-01T00:00:00.000Z";
        for (const auto &event : {first, last}) {
            Message row;
            row.id = event.id;
            row.nick = event.nick;
            row.text = event.text;
            row.time = event.time;
            row.timestamp = event.timestamp;
            app.storage_.append(room.id, row);
            app.insert(room, *app.storage_.message(room.id, row.id), false);
        }
        auto unknown = tiedHistoryRow(room, "m-unknown");
        unknown.time.clear(); // Numeric receipt seconds are not a server-time tie proof.
        completeTiedHistory(app, room, {unknown}, HistoryDirection::Around,
                            "unknown-time-owned-around");
        const vector<string> native{first.id, last.id, unknown.id};
        assertHistoryIds(room.messages, native);
        assertHistoryIds(app.storage_.history(room.id, -1), native);
        const auto untimed = app.storage_.message(room.id, unknown.id);
        assert(untimed && untimed->time.empty() && untimed->timestamp == unknown.timestamp);
        // Receipt-time coincidence must not confirm an ordering that prevents a
        // subsequent authoritative equal-server-time response from ordering its rows.
        completeTiedHistory(app, room, {last, first}, HistoryDirection::Latest,
                            "valid-time-after-unknown-around");
        const vector<string> authoritative{last.id, first.id, unknown.id};
        assertHistoryIds(room.messages, authoritative);
        Storage reopened;
        assertHistoryIds(reopened.history(room.id, -1), authoritative);
        assert(reopened.message(room.id, unknown.id)->time.empty());
    }
    static void historyReconciliationPreservesUnrelatedGhostPositions() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("history-unrelated-ghost-order", "#room");
        const vector<string> ghosts{"z-native-first", "a-native-second"};
        const vector<int64_t> ranks{9, 3};
        // Echo time correction can leave native positions intentionally different
        // from rank order. These model-only rows are not part of this response.
        for (size_t i = 0; i < ghosts.size(); ++i) {
            Message ghost;
            ghost.id = ghosts[i];
            ghost.label = "queued-" + ghosts[i];
            ghost.nick = "Me";
            ghost.text = "untouched optimistic row";
            ghost.time = "2026-10-31T00:00:00.123456789Z";
            ghost.timestamp = ghost.orderingTimestamp = 1793404800;
            ghost.historyOrder = ranks[i];
            ghost.own = ghost.pending = true;
            ghost.sendStatus = SendStatus::Queued;
            room.messages.push_back(std::move(ghost));
        }
        app.messageCount_ = ghosts.size();
        auto first = tiedHistoryRow(room, "q-target-first");
        auto last = tiedHistoryRow(room, "b-target-last");
        for (const auto &event : {first, last}) {
            Message row;
            row.id = event.id;
            row.nick = event.nick;
            row.text = event.text;
            row.time = event.time;
            row.timestamp = event.timestamp;
            app.storage_.append(room.id, row);
            app.insert(room, *app.storage_.message(room.id, row.id), false);
        }
        assertHistoryIds(room.messages, {ghosts[0], ghosts[1], first.id, last.id});
        completeTiedHistory(app, room, {last, first}, HistoryDirection::Latest,
                            "reconcile-only-returned-cohort");
        assertHistoryIds(room.messages, {ghosts[0], ghosts[1], last.id, first.id});
        assertHistoryIds(app.storage_.history(room.id, -1), {last.id, first.id});
        for (size_t i = 0; i < ghosts.size(); ++i) {
            const auto &row = room.messages[i];
            assert(row.id == ghosts[i] && row.label == "queued-" + ghosts[i] && row.nick == "Me" &&
                   row.text == "untouched optimistic row" &&
                   row.time == "2026-10-31T00:00:00.123456789Z" && row.timestamp == 1793404800 &&
                   row.orderingTimestamp == 1793404800 && row.historyOrder == ranks[i] &&
                   row.storageSequence == 0 && row.own && row.pending && !row.history &&
                   row.sendStatus == SendStatus::Queued);
            assert(!app.storage_.message(room.id, ghosts[i]));
        }
    }
    static void sameTimestampLatestThenOwnedBefore() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("same-time-native65", "#room");
        // Explicit wire chronology (00..64), deliberately unrelated to ID/text ordering.
        const vector<string> expected{
            "rQ", "aV", "zD", "bK", "yH", "cP", "xB", "dN", "wF", "eT", "vJ", "fR", "uL",
            "gX", "tC", "hZ", "sA", "iW", "Rj", "Ak", "Zl", "Bm", "Yn", "Co", "Xp", "Dq",
            "Wr", "Es", "Vt", "Fu", "Uv", "Gw", "Tx", "Hy", "Sz", "I0", "q9", "J1", "p8",
            "K2", "o7", "L3", "n6", "M4", "m5", "N5", "l4", "O6", "k3", "P7", "j2", "Q8",
            "i1", "S9", "h0", "T0", "g9", "U1", "f8", "V2", "e7", "W3", "d6", "X4", "c5"};
        vector<Event> latest, before;
        for (size_t i = 0; i < expected.size(); ++i)
            (i < 17 ? before : latest).push_back(tiedHistoryRow(room, expected[i]));
        completeTiedHistory(app, room, latest, HistoryDirection::Latest, "same-time-latest");
        const vector<string> tail(expected.begin() + 17, expected.end());
        assertHistoryIds(room.messages, tail);
        assertHistoryIds(app.storage_.history(room.id, -1), tail);
        map<string, int64_t> originalSequences;
        for (const auto &row : room.messages) {
            assert(row.storageSequence > 0);
            originalSequences.emplace(row.id, row.storageSequence);
        }
        completeTiedHistory(app, room, before, HistoryDirection::Before, "same-time-demand",
                            {tail.front(), latest.front().time});
        const auto assertRows = [&](const auto &rows) {
            assertHistoryIds(rows, expected);
            for (const auto &row : rows) {
                assert(row.time == latest.front().time && row.timestamp == 1793491200);
                if (originalSequences.contains(row.id))
                    assert(row.storageSequence == originalSequences.at(row.id));
            }
        };
        assertRows(room.messages);
        assertRows(app.storage_.history(room.id, -1));
        Storage reopened;
        assertRows(reopened.history(room.id, -1));
        // Ordinary local-first scrolling must use rank, not insertion seq, at this tie.
        room.messages.clear();
        room.sourceMessageIndex.clear();
        app.messageCount_ = 0;
        auto retainedTail = reopened.history(room.id, 48);
        assertHistoryIds(retainedTail, tail);
        for (auto &row : retainedTail)
            app.insert(room, std::move(row), false);
        app.action({"history", room.id, {}, {}});
        assertRows(room.messages);
        assert(app.historyPages_.empty() && app.messageCount_ == expected.size());
        // Older-first local insertion is a separate comparator path: every prefix row
        // has a later SQL identity, but an earlier durable tie rank than the cached tail.
        room.messages.clear();
        room.sourceMessageIndex.clear();
        app.messageCount_ = 0;
        auto prefix = reopened.history(room.id, -1, tail.front());
        assertHistoryIds(prefix, vector<string>(expected.begin(), expected.begin() + 17));
        for (auto &row : prefix)
            app.insert(room, std::move(row), false);
        retainedTail = reopened.history(room.id, 48);
        for (auto &row : retainedTail)
            app.insert(room, std::move(row), false);
        assertRows(room.messages);
        for (const auto &id : expected) {
            const auto *resolved = sourceMessage(app.model, room.id, id);
            assert(resolved && resolved->id == id);
        }
    }
    static void sameTimestampCanonicalContextAndConfirmedOverlap() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("same-time-context-order", "#room");
        auto last = tiedHistoryRow(room, "a-last");
        auto first = tiedHistoryRow(room, "z-first");
        auto own = tiedHistoryRow(room, "m-own-context");
        own.nick = "Me";
        own.own = true;
        // Seed canonical existing rows in the opposite arrival order, unconfirmed
        // as a page order; context and already-existing own rows still anchor it.
        for (const auto &event : {last, own}) {
            Message row;
            row.id = event.id;
            row.nick = event.nick;
            row.text = event.text;
            row.time = event.time;
            row.timestamp = event.timestamp;
            row.own = event.own;
            app.storage_.append(room.id, row);
            app.insert(room, *app.storage_.message(room.id, row.id), false);
        }
        const auto ownSeq = app.storage_.message(room.id, own.id)->storageSequence;
        own.tags["draft/chathistory-context"] = "1";
        completeTiedHistory(app, room, {first, own, last}, HistoryDirection::Latest,
                            "canonical-context");
        const vector<string> expected{first.id, own.id, last.id};
        assertHistoryIds(room.messages, expected);
        assertHistoryIds(app.storage_.history(room.id, -1), expected);
        assert(app.storage_.message(room.id, own.id)->storageSequence == ownSeq);
        // A contradictory overlapping response cannot reverse confirmed source order.
        completeTiedHistory(app, room, {last, own, first}, HistoryDirection::Latest,
                            "contradictory-confirmed-overlap");
        assertHistoryIds(room.messages, expected);
        Storage reopened;
        assertHistoryIds(reopened.history(room.id, -1), expected);
    }
    static void materializedOwnHistoryKeepsConfirmedNativeNeighbors() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("materialized-own-native-neighbors", "#room");
        app.model.networks[room.server].nick = "Me";
        auto first = tiedHistoryRow(room, "z-confirmed-first");
        auto last = tiedHistoryRow(room, "a-confirmed-last");
        completeTiedHistory(app, room, {first, last}, HistoryDirection::Latest,
                            "confirm-native-neighbors");
        const auto firstSeq = room.messages.front().storageSequence;
        const auto lastSeq = room.messages.back().storageSequence;
        Message optimistic;
        optimistic.id = "local:materialized-middle";
        optimistic.label = "materialized-middle-label";
        optimistic.nick = "Me";
        optimistic.text = "own middle row";
        optimistic.time = first.time;
        optimistic.timestamp = optimistic.orderingTimestamp = first.timestamp;
        optimistic.own = optimistic.pending = true;
        optimistic.sendStatus = SendStatus::Queued;
        room.messages.insert(room.messages.begin() + 1, std::move(optimistic));
        room.sourceMessageIndex.clear();
        ++app.messageCount_;
        auto middle = tiedHistoryRow(room, "m-canonical-middle");
        middle.nick = "Me";
        middle.text = "own middle row";
        middle.label = "materialized-middle-label";
        middle.own = true;
        completeTiedHistory(app, room, {middle}, HistoryDirection::Around,
                            "materialize-between-confirmed-neighbors");
        const vector<string> expected{first.id, middle.id, last.id};
        assertHistoryIds(room.messages, expected);
        Storage reopened;
        assertHistoryIds(reopened.history(room.id, -1), expected);
        assert(room.messages.front().storageSequence == firstSeq &&
               room.messages.back().storageSequence == lastSeq &&
               room.messages[1].storageSequence > 0 &&
               room.messages[1].sendStatus == SendStatus::Confirmed &&
               room.messages[1].label == middle.label);
        completeTiedHistory(app, room, {last, middle, first}, HistoryDirection::Latest,
                            "preserve-materialized-confirmed-source-order");
        assertHistoryIds(room.messages, expected);
        assertHistoryIds(reopened.history(room.id, -1), expected);
    }
    static void sameTimestampRankReconciliationRollback() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("same-time-rank-rollback", "#room");
        auto middle = tiedHistoryRow(room, "q-middle");
        auto last = tiedHistoryRow(room, "b-last");
        completeTiedHistory(app, room, {middle, last}, HistoryDirection::Latest, "rank-seed");
        const vector<string> original{middle.id, last.id};
        map<string, std::pair<int64_t, int64_t>> identities;
        for (const auto &row : room.messages)
            identities.emplace(row.id, std::pair{row.storageSequence, row.historyOrder});
        const auto state = room.historyState;
        const auto count = app.messageCount_;
        sqlite3 *fault = nullptr;
        const auto database =
            std::filesystem::path(std::getenv("XDG_DATA_HOME")) / "blastirc/state.sqlite3";
        assert(sqlite3_open(database.c_str(), &fault) == SQLITE_OK);
        assert(
            sqlite3_exec(fault,
                         "CREATE TRIGGER reject_reconciled_history BEFORE INSERT ON history_state "
                         "WHEN NEW.buffer='same-time-rank-rollback/#room' "
                         "AND EXISTS(SELECT 1 FROM messages WHERE buffer=NEW.buffer "
                         "AND id='z-first' AND tie_order=0) "
                         "AND EXISTS(SELECT 1 FROM messages WHERE buffer=NEW.buffer "
                         "AND id='q-middle' AND tie_order=1) BEGIN "
                         "SELECT RAISE(ABORT,'rank reconciliation rejected'); END;",
                         nullptr, nullptr, nullptr) == SQLITE_OK);
        Application::HistoryPage page;
        page.server = room.server;
        page.buffer = room.id;
        page.request.target = room.target;
        page.request.direction = HistoryDirection::Before;
        page.request.first = {middle.id, middle.time};
        auto first = tiedHistoryRow(room, "z-first");
        page.events = {first};
        Event end;
        end.tags = {{"direction", "before"},     {"count", "1"},
                    {"oldest-id", first.id},     {"newest-id", first.id},
                    {"oldest-time", first.time}, {"newest-time", first.time}};
        bool failed = false;
        try {
            app.applyHistoryPage(page, end);
        } catch (const std::exception &error) {
            failed = string(error.what()).find("rank reconciliation rejected") != string::npos;
        }
        assert(failed && app.messageCount_ == count);
        const auto assertRestored = [&](const auto &rows) {
            assertHistoryIds(rows, original);
            for (const auto &row : rows) {
                const auto identity = identities.at(row.id);
                assert(row.storageSequence == identity.first &&
                       row.historyOrder == identity.second && row.time == middle.time &&
                       row.timestamp == middle.timestamp);
            }
        };
        assertRestored(room.messages);
        assertRestored(app.storage_.history(room.id, -1));
        assert(!app.storage_.message(room.id, first.id));
        assert(room.historyState.oldest == state.oldest &&
               room.historyState.newest == state.newest &&
               room.historyState.gaps.size() == state.gaps.size());
        Storage rolledBack;
        assertRestored(rolledBack.history(room.id, -1));
        Buffer durableState;
        durableState.id = room.id;
        rolledBack.loadHistoryState(durableState);
        assert(durableState.historyState.oldest == state.oldest &&
               durableState.historyState.newest == state.newest &&
               durableState.historyState.gaps.size() == state.gaps.size());
        for (const auto &id : original)
            assert(sourceMessage(app.model, room.id, id));
        assert(!sourceMessage(app.model, room.id, first.id));
        assert(sqlite3_exec(fault, "DROP TRIGGER reject_reconciled_history", nullptr, nullptr,
                            nullptr) == SQLITE_OK);
        sqlite3_close(fault);
        app.applyHistoryPage(page, end);
        const vector<string> expected{first.id, middle.id, last.id};
        assertHistoryIds(room.messages, expected);
        Storage reopened;
        assertHistoryIds(reopened.history(room.id, -1), expected);
        for (const auto &id : original)
            assert(app.storage_.message(room.id, id)->storageSequence == identities.at(id).first);
    }
    static void historyWriterRollback() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        auto &room = app.buffer("history-writer-rollback", "Peer", "query");
        Message anchor;
        anchor.id = "writer-anchor";
        anchor.text = "cached anchor";
        anchor.time = "2026-11-01T00:00:00.000Z";
        anchor.timestamp = 1793491200;
        app.storage_.append(room.id, anchor);
        room.messages.push_back(*app.storage_.message(room.id, anchor.id));
        app.messageCount_ = 1;
        room.historyState.oldest = room.historyState.newest = {anchor.id, anchor.time};
        HistoryGap existing;
        existing.older = {"older-anchor", "2026-10-31T00:00:00.000Z"};
        existing.newer = {anchor.id, anchor.time};
        room.historyState.gaps.push_back(existing);
        app.storage_.saveHistoryState(room);
        const auto before = room.historyState;
        sqlite3 *fault = nullptr;
        const auto database =
            std::filesystem::path(std::getenv("XDG_DATA_HOME")) / "blastirc/state.sqlite3";
        assert(sqlite3_open(database.c_str(), &fault) == SQLITE_OK);
        assert(sqlite3_exec(fault,
                            "CREATE TRIGGER reject_history_page BEFORE INSERT ON messages "
                            "WHEN NEW.id='writer-second' BEGIN "
                            "SELECT RAISE(ABORT,'history writer rejected'); END;",
                            nullptr, nullptr, nullptr) == SQLITE_OK);
        const auto complete = [&] {
            const string label = "writer-page";
            Application::HistoryPage page;
            page.server = room.server;
            page.buffer = room.id;
            page.session = app.model.networks[room.server].sessionGeneration;
            page.request.target = room.target;
            page.request.requestId = label;
            page.request.direction = HistoryDirection::Latest;
            for (const auto &id : {"writer-first", "writer-second"}) {
                Event message;
                message.type = "message";
                message.server = room.server;
                message.target = room.target;
                message.label = label;
                message.id = id;
                message.nick = "Other";
                message.text = "completed history page";
                message.time = id == string("writer-first") ? "2026-11-02T00:00:00.000Z"
                                                            : "2026-11-02T01:00:00.000Z";
                message.history = true;
                page.events.push_back(std::move(message));
            }
            app.historyPages_[label] = std::move(page);
            app.activeHistory_[label] = room.id;
            room.loading = true;
            Event end;
            end.type = "history_end";
            end.server = room.server;
            end.target = room.target;
            end.label = label;
            end.tags = {{"direction", "latest"},
                        {"count", "2"},
                        {"limit", "50"},
                        {"oldest-id", "writer-first"},
                        {"newest-id", "writer-second"},
                        {"oldest-time", "2026-11-02T00:00:00.000Z"},
                        {"newest-time", "2026-11-02T01:00:00.000Z"}};
            app.reduce(end);
        };
        complete();
        assert(!room.loading && room.messages.size() == 1 && room.messages.front().id == anchor.id);
        const auto log = std::find_if(
            app.model.buffers.begin(), app.model.buffers.end(), [&](const auto &entry) {
                return entry.second.server == room.server && entry.second.kind == "server";
            });
        assert(log != app.model.buffers.end() && log->second.messages.size() == 1);
        const auto &failure = log->second.messages.front();
        assert(failure.presence && failure.text.find("history writer rejected") != string::npos);
        const string failureId = failure.id;
        const auto loadedCount = [&] {
            size_t count = 0;
            for (const auto &[id, b] : app.model.buffers)
                if (b.kind != "search" && b.kind != "mentions")
                    count += b.messages.size();
            return count;
        };
        assert(app.messageCount_ == loadedCount());
        assert(!app.storage_.message(room.id, "writer-first") &&
               !app.storage_.message(room.id, "writer-second"));
        const auto unchanged = [&](const HistoryState &state) {
            assert(state.oldest == before.oldest && state.newest == before.newest &&
                   state.beginning == before.beginning && state.gaps.size() == 1 &&
                   state.gaps.front().id == before.gaps.front().id &&
                   state.gaps.front().older == before.gaps.front().older &&
                   state.gaps.front().newer == before.gaps.front().newer);
        };
        unchanged(room.historyState);
        Buffer restored = room;
        restored.historyState = {};
        app.storage_.loadHistoryState(restored);
        unchanged(restored.historyState);
        assert(sqlite3_exec(fault, "DROP TRIGGER reject_history_page", nullptr, nullptr, nullptr) ==
               SQLITE_OK);
        sqlite3_close(fault);
        complete(); // The same page remains retryable after a real writer failure.
        assert(!room.loading && room.messages.size() == 3);
        assert(log->second.messages.size() == 1 && log->second.messages.front().id == failureId &&
               log->second.messages.front().presence &&
               log->second.messages.front().text.find("history writer rejected") != string::npos);
        assert(app.messageCount_ == loadedCount());
        assert(app.storage_.message(room.id, "writer-first") &&
               app.storage_.message(room.id, "writer-second"));
        assert(room.historyState.newest.id == "writer-second");
    }
    static void historyWavePlanning() {
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        const string server = "history-wave-plan";
        app.channelTypes_[server] = "#";
        auto &session = app.historySessions_[server];
        vector<string> changed;
        for (int i = 0; i < 15; ++i) {
            auto &b = app.buffer(server, "Peer" + std::to_string(i), "query");
            changed.push_back(b.id);
            session.advertised[app.fold(server, b.target)] = {
                b.target, i == 0 ? "2026-11-02T00:00:00.000Z" : "2026-11-03T00:00:00.000Z"};
        }
        auto &viewed = app.model.buffers.at(changed.front());
        viewed.archived = viewed.muted = true;
        app.model.activeBuffer = viewed.id;
        app.model.settings.pinnedBuffers = {changed[2], changed[1]};
        auto &unchanged = app.buffer(server, "Current", "query");
        unchanged.historyState.newest = {"opaque-CURRENT", "2026-11-04T00:00:00.001Z"};
        session.advertised[app.fold(server, unchanged.target)] = {unchanged.target,
                                                                  "2026-11-04T00:00:00.999Z"};
        auto &unadvertised = app.buffer(server, "NoAdvert", "query");
        unadvertised.historyState.newest = {"opaque-cursor", "2026-11-01T00:00:00.000Z"};
        session.advertised["#unknown"] = {"#unknown", "2026-11-05T00:00:00.000Z"};
        app.planHistory(server);
        assert(session.visible.size() == 12 && session.background.size() == 3);
        assert(session.visible[0] == viewed.id && session.visible[1] == changed[2] &&
               session.visible[2] == changed[1]);
        set<string> planned(session.visible.begin(), session.visible.end());
        planned.insert(session.background.begin(), session.background.end());
        assert(planned == set<string>(changed.begin(), changed.end()));
        assert(unchanged.initialHistorySync == HistorySyncState::Idle &&
               unadvertised.initialHistorySync == HistorySyncState::Idle);
        for (const auto &id : session.background)
            assert(app.model.buffers.at(id).initialHistorySync == HistorySyncState::Idle);
        assert(session.nextTarget > app.model.now);
        // Older-target seeds only include advertised changed rooms.
        session.visible.clear();
        session.background.clear();
        for (const auto &id : changed)
            app.model.buffers.at(id).initialHistorySync = HistorySyncState::Idle;
        session.advertised.clear();
        session.advertised[app.fold(server, viewed.target)] = {viewed.target,
                                                               "2026-11-06T00:00:00.000Z"};
        auto &noCursor = app.buffer(server, "Cursorless", "query");
        app.planHistory(server, true);
        assert(session.seeds.size() == 1 && session.seeds.front() == viewed.id);
        assert(std::find(session.seeds.begin(), session.seeds.end(), noCursor.id) ==
               session.seeds.end());
    }
    static void historyBackfillCheckpoints() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        for (int outcome = 0; outcome < 3; ++outcome) {
            const bool failed = outcome == 1, retired = outcome == 2;
            const bool checkpointed = !failed;
            const string server = "backfill-outcome-" + std::to_string(outcome);
            ServerConfig config;
            config.name = server;
            app.clients_[server] = std::make_unique<NetworkClient>(config, Identity{});
            app.model.networks[server].state = "Ready";
            app.model.networks[server].caps.insert("draft/chathistory");
            app.channelTypes_[server] = "#";
            auto &session = app.historySessions_[server];
            session.backfill = true;
            session.lower = "1970-01-01T00:00:00.000Z";
            session.upper = "2026-10-01T00:00:00.000Z";
            session.durable.watermark = "2026-11-01T00:00:00.000Z";
            session.durable.backfillUpper = session.upper;
            app.storage_.saveHistoryDiscovery(server, session.durable);
            Application::HistoryPage targets;
            targets.server = server;
            targets.request.direction = HistoryDirection::Targets;
            targets.request.limit = 100;
            Event advertised;
            advertised.type = "history_target";
            advertised.target = "OlderPeer";
            advertised.time = "2026-09-01T00:00:00.000Z";
            targets.events.push_back(advertised);
            if (retired) {
                advertised.target = "RemainingPeer";
                targets.events.push_back(advertised);
            }
            Event end;
            end.type = "history_end";
            end.server = server;
            end.tags = {{"direction", "targets"},
                        {"count", retired ? "2" : "1"},
                        {"end", "1"},
                        {"limit", "100"}};
            app.finishHistoryPage(std::move(targets), end, true, true);
            assert(session.seeds.size() == (retired ? 2u : 1u) &&
                   session.checkpoint == session.lower);
            app.scheduleHistory(); // The paced seed is not eligible yet.
            assert(app.storage_.historyDiscovery(server).backfillUpper ==
                   "2026-10-01T00:00:00.000Z");
            Application::HistoryPage seed;
            seed.server = server;
            seed.buffer = session.seeds.front();
            seed.request.target = app.model.buffers.at(seed.buffer).target;
            seed.seed = seed.backfillSeed = true;
            seed.request.initial = true;
            session.seeds.pop_front();
            app.historyPages_["held-seed"] = seed;
            app.scheduleHistory(); // Empty queue is not proof while its seed is in flight.
            assert(!app.storage_.historyDiscovery(server).backfillComplete);
            app.historyPages_.erase("held-seed");
            end.label = "held-seed";
            end.tags = {{"direction", "latest"}, {"count", "0"}};
            if (failed || retired) {
                end.tags["error"] = failed ? "invalid page parameters" : "target unavailable";
                end.tags["failure-code"] = failed ? "INVALID_PARAMS" : "INVALID_TARGET";
            }
            app.finishHistoryPage(std::move(seed), end, !failed && !retired, false);
            if (retired) {
                assert(!session.seedFailed && session.seeds.size() == 1);
                app.scheduleHistory();
                assert(!app.storage_.historyDiscovery(server).backfillComplete &&
                       app.storage_.historyDiscovery(server).backfillUpper ==
                           "2026-10-01T00:00:00.000Z");
                Application::HistoryPage remaining;
                remaining.server = server;
                remaining.buffer = session.seeds.front();
                remaining.seed = remaining.backfillSeed = true;
                remaining.request.initial = true;
                remaining.request.target = app.model.buffers.at(remaining.buffer).target;
                session.seeds.pop_front();
                end.label = "remaining-seed";
                end.tags = {{"direction", "latest"}, {"count", "0"}};
                app.finishHistoryPage(std::move(remaining), end, true, false);
            }
            app.scheduleHistory();
            const auto saved = app.storage_.historyDiscovery(server);
            assert(saved.watermark == "2026-11-01T00:00:00.000Z");
            assert(saved.backfillComplete == checkpointed);
            assert(saved.backfillUpper ==
                   (checkpointed ? "1970-01-01T00:00:00.000Z" : "2026-10-01T00:00:00.000Z"));
        }
    }
    static void saturatedDiscoveryFailsSafely() {
        Application app;
        app.model = Model{};
        const string server = "saturated-discovery";
        app.channelTypes_[server] = "#";
        auto &session = app.historySessions_[server];
        session.lower = "2026-10-01T00:00:00.000Z";
        session.upper = "2026-11-01T00:00:00.001Z";
        session.tieTime = "2026-11-01T00:00:00.000Z";
        session.tieTargets = {"peer"};
        session.durable.watermark = "2026-10-31T00:00:00.000Z";
        app.storage_.saveHistoryDiscovery(server, session.durable);
        Application::HistoryPage page;
        page.server = server;
        page.request.direction = HistoryDirection::Targets;
        page.request.limit = 2;
        Event target;
        target.type = "history_target";
        target.target = "Peer";
        target.time = session.tieTime;
        page.events = {target, target}; // Saturated repeated wire records, not dedup count.
        Event end;
        end.server = server;
        end.tags = {{"direction", "targets"}, {"count", "2"}, {"limit", "2"}};
        app.finishHistoryPage(std::move(page), end, true, false);
        assert(session.discoveryFailed && !session.discovering);
        assert(app.storage_.historyDiscovery(server).watermark == "2026-10-31T00:00:00.000Z");
    }
    static void localHistorySkipsProvisionalWindowEdge() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("local-window-edge", "#room");
        vector<Message> rows;
        for (int i = 0; i < 205; ++i) {
            Message row;
            row.id = "window-" + std::to_string(i);
            row.timestamp = 1793491200;
            const string millis = i < 10    ? "00" + std::to_string(i)
                                  : i < 100 ? "0" + std::to_string(i)
                                            : std::to_string(i);
            row.time = "2026-11-01T00:00:00." + millis + "Z";
            row.text = row.id;
            row.own = i == 200;
            row.sendStatus = row.own ? SendStatus::Confirmed : SendStatus::None;
            app.storage_.append(room.id, row);
            rows.push_back(row);
        }
        for (bool explicitEcho : {false, true}) {
            room.messages.clear();
            Message echo;
            echo.id = "local:old-provisional";
            echo.timestamp = 1793491198;
            echo.time = "2026-10-31T23:59:58.000Z";
            echo.own = true;
            echo.sendStatus = SendStatus::Unknown;
            room.messages.push_back(echo);
            Message presence;
            presence.id = "hidden-presence";
            presence.timestamp = 1793491199;
            presence.time = "2026-10-31T23:59:59.000Z";
            presence.presence = true;
            room.messages.push_back(presence);
            for (size_t i = 200; i < rows.size(); ++i)
                room.messages.push_back(rows[i]);
            assert(oldestHistoryMessage(room)->id == "window-200");
            app.action({"history", room.id, {}, explicitEcho ? echo.id : string{}});
            for (const auto &row : rows)
                assert(std::count_if(room.messages.begin(), room.messages.end(),
                                     [&](const auto &loaded) { return loaded.id == row.id; }) == 1);
        }
    }
    static void retainedHistoryCursors() {
        for (const bool automatic : {false, true}) {
            Application app;
            app.model = Model{};
            app.model.settings.retentionDays = 0;
            app.storage_.prune(app.model.settings);
            auto &room =
                app.buffer(automatic ? "preload-stale-cursor" : "manual-stale-cursor", "#room");
            for (const auto *id : {"older-a", "older-b", "stale-anchor", "newer"}) {
                Message row;
                row.id = id;
                row.text = id;
                row.time = "2026-11-01T00:00:00.500Z";
                row.timestamp = 1793491200;
                app.storage_.append(room.id, row, {}, 0, false, &room);
            }
            room.messages.push_back(*app.storage_.message(room.id, "stale-anchor"));
            room.messages.push_back(*app.storage_.message(room.id, "newer"));
            app.messageCount_ = room.messages.size();
            app.storage_.eraseMessage(room.id, "stale-anchor");
            if (automatic) {
                app.model.activeBuffer = room.id;
                app.model.now = 1;
                app.preloadScrollback();
                app.model.now = 2;
                app.preloadScrollback();
            } else {
                app.action({"history", room.id, {}, "stale-anchor"});
            }
            assert(room.messages.size() == 4 && room.messages[0].id == "older-a" &&
                   room.messages[1].id == "older-b" && room.messages[2].id == "stale-anchor" &&
                   room.messages[3].id == "newer");
            app.action({"history", room.id, {}, "stale-anchor"});
            for (const auto *id : {"older-a", "older-b", "stale-anchor", "newer"})
                assert(std::count_if(room.messages.begin(), room.messages.end(),
                                     [&](const auto &row) { return row.id == id; }) == 1);
            assert(app.model.status.find("history cursor") == string::npos);

            Message untimed;
            untimed.id = "untimed-history";
            untimed.history = true;
            assert(app.store(room, untimed, false));
            const auto stored = app.storage_.message(room.id, untimed.id);
            assert(stored && untimed.storageSequence == stored->storageSequence &&
                   untimed.orderingTimestamp > 0 &&
                   untimed.orderingTimestamp == stored->orderingTimestamp);
        }
    }
    static void preloadActiveScrollback() {
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        auto &room = app.buffer("preload", "#room");
        auto &other = app.buffer("preload", "Peer", "query");
        auto write = app.storage_.historyWrite();
        for (int i = 0; i < 625; ++i) {
            Message row;
            row.id = "chat-" + std::to_string(i);
            row.timestamp = 1793491200 + i * 2;
            row.text = row.id;
            app.storage_.append(room.id, row, {}, 0, false, &room);
            row.id = "presence-" + std::to_string(i);
            ++row.timestamp;
            row.presence = true;
            app.storage_.append(room.id, row);
        }
        write.commit();
        for (auto &row : app.storage_.history(room.id))
            room.messages.push_back(std::move(row));
        Message livePresence;
        livePresence.id = "live-presence";
        livePresence.presence = true;
        room.messages.push_front(livePresence);
        app.messageCount_ = room.messages.size();
        assert(room.messages.size() == 201 && oldestHistoryMessage(room)->id == "chat-425");

        app.model.activeBuffer = other.id;
        app.preloadScrollback();
        app.model.now = 1;
        app.model.activeBuffer = room.id;
        app.preloadScrollback();
        assert(oldestHistoryMessage(room)->id == "chat-425" && other.messages.empty());
        app.model.now = 2;
        app.preloadScrollback();
        assert(oldestHistoryMessage(room)->id == "chat-375");
        for (int tick = 0; tick < 10; ++tick) {
            app.model.now += 0.016;
            app.preloadScrollback();
        }
        assert(room.messages.size() == 601 && oldestHistoryMessage(room)->id == "chat-25" &&
               other.messages.empty() && app.activeHistory_.empty() && app.model.effects.empty());
        assert(std::count_if(room.messages.begin(), room.messages.end(),
                             [](const auto &row) { return row.presence; }) == 1);

        app.action({"history", room.id, {}, {}});
        assert(room.messages.size() == 626 && oldestHistoryMessage(room)->id == "chat-0");
    }
    static void preloadResumesWhenCacheHasRoom() {
        Application app;
        app.model = Model{};
        app.messageCount_ = 0;
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        app.model.settings.maxMessages = 201;
        auto &room = app.buffer("preload-cap", "#room");
        auto &other = app.buffer("preload-cap", "#other");
        auto write = app.storage_.historyWrite();
        for (int i = 0; i < 201; ++i) {
            Message row;
            row.id = "cap-" + std::to_string(i);
            row.timestamp = 1793491200 + i;
            app.storage_.append(room.id, row, {}, 0, false, &room);
        }
        write.commit();
        for (auto &row : app.storage_.history(room.id))
            app.insert(room, std::move(row), false);
        Message presence;
        presence.id = "transient-presence";
        presence.presence = true;
        app.insert(other, std::move(presence), false);
        app.model.activeBuffer = room.id;
        app.model.now = 0;
        app.preloadScrollback();
        app.model.now = 1;
        app.preloadScrollback();
        assert(app.messageCount_ == 201 && oldestHistoryMessage(room)->id == "cap-1");

        app.action({"close_buffer", other.id, {}, {}});
        app.preloadScrollback();
        assert(app.model.activeBuffer == room.id && app.messageCount_ == 201 &&
               oldestHistoryMessage(room)->id == "cap-0");
    }
    static void discoveredLatestHistory() {
        RenameDrainPeer peer;
        Application app;
        app.model = Model{};
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        Identity identity;
        identity.nick = "Me";
        ServerConfig server;
        server.name = "discovered-history";
        server.host = "127.0.0.1";
        server.port = peer.port;
        server.tls = false;
        app.model.identities = {identity};
        app.model.servers = {server};
        app.clients_[server.name] = std::make_unique<NetworkClient>(server, identity);
        auto &client = *app.clients_.at(server.name);
        auto &network = app.model.networks[server.name];
        auto &viewed = app.buffer(server.name, "Viewed", "query");
        auto &pinned = app.buffer(server.name, "Pinned", "query");
        auto &unchanged = app.buffer(server.name, "Unchanged", "query");
        auto &room = app.buffer(server.name, "#room");
        room.joined = true;
        viewed.muted = true; // Viewing wins over background mute priority.
        app.model.activeBuffer = viewed.id;
        app.model.settings.pinnedBuffers = {pinned.id};
        unchanged.historyState.newest = {"already-current", "2026-11-02T00:00:00.900Z"};
        Message cached;
        cached.id = "cached-tail";
        cached.text = "cached transcript remains visible";
        cached.time = "2026-11-01T00:00:00.000Z";
        cached.timestamp = 1793491200;
        app.storage_.append(room.id, cached);
        room.messages.push_back(cached);
        room.historyState.oldest = room.historyState.newest = {cached.id, cached.time};
        app.storage_.saveHistoryState(room);
        HistoryDiscovery checkpoint;
        checkpoint.watermark = "2026-10-31T00:00:00.000Z";
        checkpoint.backfillComplete = true; // Isolate reconnect discovery from older-target work.
        app.storage_.saveHistoryDiscovery(server.name, checkpoint);
        client.start();
        peer.accept();
        peer.expect("CAP", {"LS", "302"});
        peer.send(":server CAP * LS :batch draft/chathistory server-time");
        peer.expect("NICK", {identity.nick});
        peer.expect("USER", {identity.username, "0", "*", identity.realname});
        peer.expect("CAP", {"REQ", "batch draft/chathistory server-time"});
        peer.send(":server CAP Me ACK :batch draft/chathistory server-time");
        peer.expect("CAP", {"END"});
        peer.send(":server 001 Me :Welcome");
        // Reconnect membership can arrive before discovery admits LATEST. This
        // later live island must not replace the existing protocol newest boundary.
        peer.send("@msgid=new-live-join;time=2026-11-02T04:00:00.000Z :Me!u@h JOIN #room");
        peer.expect("WHO", {"#room"}); // The real own-JOIN path requests presence independently.
        peer.send(":server 315 Me #room :End of WHO list");
        peer.send(":server 366 Me #room :End of NAMES list");
        peer.send(":server 005 Me CHANTYPES=# CHATHISTORY=100 :supported");
        peer.send(":server 376 Me :End of MOTD");
        const auto drain = [&] {
            for (auto &event : client.poll())
                app.reduce(std::move(event));
            app.scheduleHistory();
        };
        const auto wait = [&](const auto &predicate) {
            const auto deadline = RenameDrainPeer::Clock::now() + std::chrono::seconds(5);
            do {
                drain();
                if (predicate())
                    return;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } while (RenameDrainPeer::Clock::now() < deadline);
            throw std::runtime_error("Discovered-history reduction deadline expired");
        };
        wait([&] { return network.state == "Ready" && !app.historyPages_.empty(); });
        const auto discovery = peer.read();
        assert(discovery.command == "CHATHISTORY" && discovery.params.size() == 4 &&
               discovery.params[0] == "TARGETS");
        assert(discovery.params[2] == "timestamp=2026-10-30T23:59:50.000Z");
        assert(viewed.messages.empty() && room.messages.size() == 2);
        // Duplicate advertisements normalize target identity and retain the newest time.
        peer.send(":server BATCH +targets draft/chathistory-targets");
        peer.send("@batch=targets :server CHATHISTORY TARGETS Viewed 2026-11-02T00:00:00.000Z");
        peer.send("@batch=targets :server CHATHISTORY TARGETS viewed 2026-11-01T00:00:00.000Z");
        peer.send("@batch=targets :server CHATHISTORY TARGETS Pinned 2026-11-02T01:00:00.000Z");
        peer.send("@batch=targets :server CHATHISTORY TARGETS #room 2026-11-02T02:00:00.000Z");
        peer.send("@batch=targets :server CHATHISTORY TARGETS Unchanged 2026-11-02T00:00:00.000Z");
        peer.send("@batch=targets :server CHATHISTORY TARGETS #unknown 2026-11-02T03:00:00.000Z");
        peer.send(":server BATCH -targets");
        wait([&] {
            return app.historySessions_.at(server.name).upper == "2026-11-01T00:00:00.001Z";
        });
        assert(app.storage_.historyDiscovery(server.name).watermark == checkpoint.watermark);
        const auto continuation = peer.read();
        assert(continuation.command == "CHATHISTORY" && continuation.params.size() == 4 &&
               continuation.params[0] == "TARGETS" &&
               continuation.params[1] == "timestamp=2026-11-01T00:00:00.001Z" &&
               continuation.params[2] == discovery.params[2]);
        // Replay an exclusive-boundary tie cohort once; a short repeat advances
        // to its exact time without claiming a fully enumerated timestamp cohort.
        peer.send(":server BATCH +tie draft/chathistory-targets");
        peer.send("@batch=tie :server CHATHISTORY TARGETS VIEWED 2026-11-01T00:00:00.000Z");
        peer.send(":server BATCH -tie");
        wait([&] {
            return app.historySessions_.at(server.name).upper == "2026-11-01T00:00:00.000Z";
        });
        const auto afterTie = peer.read();
        assert(afterTie.command == "CHATHISTORY" && afterTie.params.size() == 4 &&
               afterTie.params[0] == "TARGETS" &&
               afterTie.params[1] == "timestamp=2026-11-01T00:00:00.000Z" &&
               afterTie.params[2] == discovery.params[2]);
        assert(app.storage_.historyDiscovery(server.name).watermark == checkpoint.watermark);
        peer.send("@draft/chathistory-end :server BATCH +terminal draft/chathistory-targets");
        peer.send(":server BATCH -terminal");
        wait([&] { return app.historySessions_.at(server.name).planned; });
        assert(app.storage_.historyDiscovery(server.name).watermark == checkpoint.watermark);
        peer.expect("CHATHISTORY", {"LATEST", "Viewed", "*", "50"});
        assert(!viewed.loading && unchanged.initialHistorySync == HistorySyncState::Idle);
        assert(std::none_of(app.model.buffers.begin(), app.model.buffers.end(),
                            [](const auto &entry) { return entry.second.target == "#unknown"; }));
        peer.send(":server BATCH +viewed chathistory Viewed");
        peer.send("@batch=viewed;msgid=viewed-presence;time=2026-11-01T23:00:00.000Z "
                  ":Other!u@h JOIN Viewed");
        peer.send(":server BATCH -viewed");
        wait([&] { return viewed.initialHistorySync == HistorySyncState::Idle; });
        peer.expect("CHATHISTORY", {"BEFORE", "Viewed", "msgid=viewed-presence", "50"});
        peer.send(":server BATCH +viewedcontent chathistory Viewed");
        peer.send("@batch=viewedcontent;msgid=viewed-older;time=2026-11-01T22:00:00.000Z "
                  ":Other!u@h PRIVMSG Viewed :content below a short presence-only latest page");
        peer.send(":server BATCH -viewedcontent");
        wait([&] { return app.storage_.message(viewed.id, "viewed-older").has_value(); });
        assert(!app.storage_.message(viewed.id, "viewed-presence") && !viewed.loading);
        peer.expect("CHATHISTORY", {"LATEST", "Pinned", "*", "50"});
        peer.send(":server BATCH +pinned chathistory Pinned");
        peer.send(":server BATCH -pinned");
        wait([&] { return pinned.initialHistorySync == HistorySyncState::Idle; });
        // Cached tails still fetch one newest page, never a connect-time AFTER chain.
        peer.expect("CHATHISTORY", {"LATEST", "#room", "*", "50"});
        peer.send(":server BATCH +latest chathistory #room");
        peer.send("@batch=latest;msgid=new-tail;time=2026-11-02T02:00:00.000Z "
                  ":Other!u@h PRIVMSG #room :newest page");
        // The same live JOIN appears in the newest page. Its overlap proves
        // nothing about the offline interval before this later island.
        peer.send("@batch=latest;msgid=new-live-join;time=2026-11-02T04:00:00.000Z "
                  ":Me!u@h JOIN #room");
        peer.fence();
        drain();
        assert(room.messages.size() == 2 && !app.storage_.message(room.id, "new-tail").has_value());
        peer.send(":server BATCH -latest");
        wait([&] { return room.initialHistorySync == HistorySyncState::Idle; });
        wait([&] {
            return app.storage_.historyDiscovery(server.name).watermark ==
                   "2026-11-02T04:00:00.000Z";
        });
        assert(room.messages.size() == 3 && !room.historyState.beginning &&
               room.historyState.gaps.size() == 1);
        const auto gap = room.historyState.gaps.front();
        assert(gap.id > 0 && gap.older.id == "cached-tail" && gap.newer.id == "new-tail");
        Buffer restored = room;
        restored.historyState = {};
        app.storage_.loadHistoryState(restored);
        assert(restored.historyState.gaps.size() == 1 &&
               restored.historyState.gaps.front().id == gap.id);
        // Startup itself fills the seam, including more than three full pages
        // of presence that advance the wire selector but not the content edge.
        string wireBoundary = "new-tail";
        for (int page = 0; page < 4; ++page) {
            peer.expect("CHATHISTORY", {"BEFORE", "#room", "msgid=" + wireBoundary, "50"});
            const string batch = "presence" + std::to_string(page);
            peer.send(":server BATCH +" + batch + " chathistory #room");
            for (int row = 0; row < 50; ++row)
                peer.send("@batch=" + batch + ";msgid=" + batch + "-" + std::to_string(row) +
                          ";time=2026-11-02T00:0" + std::to_string(4 - page) +
                          ":00.000Z :Other!u@h JOIN #room");
            peer.send(":server BATCH -" + batch);
            wireBoundary = batch + "-0";
            wait([&] {
                return !app.historyPages_.empty() &&
                       app.historyPages_.begin()->second.request.first.id == wireBoundary;
            });
            assert(room.historyState.gaps.front().newer.id == "new-tail" &&
                   room.messages.size() == 3);
            assert(!app.storage_.message(room.id, batch + "-0"));
        }
        for (int i = 0; i < 3; ++i) {
            const string boundary = i ? "quantum-" + std::to_string(i - 1) : wireBoundary;
            peer.expect("CHATHISTORY", {"BEFORE", "#room", "msgid=" + boundary, "50"});
            const string batch = "quantum" + std::to_string(i);
            const string id = "quantum-" + std::to_string(i);
            peer.send(":server BATCH +" + batch + " chathistory #room");
            peer.send("@batch=" + batch + ";msgid=" + id + ";time=2026-11-01T" +
                      std::to_string(23 - i) + ":00:00.000Z :Other!u@h PRIVMSG #room :gap page");
            peer.send(":server BATCH -" + batch);
            wait([&] { return app.storage_.message(room.id, id).has_value(); });
        }
        assert(room.historyState.gaps.size() == 1 && !room.historyState.beginning);
        // A repeated wire boundary stops auto-continuation without losing the gap.
        peer.expect("CHATHISTORY", {"BEFORE", "#room", "msgid=quantum-2", "50"});
        peer.send(":server BATCH +noadvance chathistory #room");
        peer.send("@batch=noadvance;msgid=quantum-2;time=2026-11-01T21:00:00.000Z "
                  ":Other!u@h PRIVMSG #room :gap page");
        peer.send(":server BATCH -noadvance");
        wait([&] { return !room.loading; });
        assert(room.historyState.gaps.size() == 1 && !room.historyState.gaps.front().unavailable);
        peer.fence();
        // Full timestamp pages replay the oldest millisecond before stepping
        // below it, including siblings omitted from a mixed boundary cohort.
        peer.send(":server 005 Me MSGREFTYPES=timestamp :supported");
        wait([&] { return app.historyReferences_[server.name] == "timestamp"; });
        app.action({"history-gap", room.id, std::to_string(gap.id), {}});
        peer.expect("CHATHISTORY", {"BEFORE", "#room", "timestamp=2026-11-01T21:00:00.001Z", "50"});
        peer.send(":server BATCH +timestampfull chathistory #room");
        for (int row = 0; row < 50; ++row) {
            const string millis = row < 10 ? "00" + std::to_string(row) : "0" + std::to_string(row);
            peer.send("@batch=timestampfull;msgid=timestamp-presence-" + std::to_string(row) +
                      ";time=2026-11-01T20:45:00." + millis + "Z :Other!u@h JOIN #room");
        }
        peer.send(":server BATCH -timestampfull");
        wait([&] {
            return std::any_of(
                app.historyPages_.begin(), app.historyPages_.end(), [](const auto &entry) {
                    return entry.second.request.first.time == "2026-11-01T20:45:00.001Z";
                });
        });
        peer.expect("CHATHISTORY", {"BEFORE", "#room", "timestamp=2026-11-01T20:45:00.001Z", "50"});
        peer.send(":server BATCH +presenceboundary chathistory #room");
        peer.send("@batch=presenceboundary;msgid=timestamp-presence-0;"
                  "time=2026-11-01T20:45:00.000Z :Other!u@h JOIN #room");
        peer.send(":server BATCH -presenceboundary");
        wait([&] {
            return std::any_of(
                app.historyPages_.begin(), app.historyPages_.end(), [](const auto &entry) {
                    return entry.second.request.first.time == "2026-11-01T20:45:00.000Z";
                });
        });
        peer.expect("CHATHISTORY", {"BEFORE", "#room", "timestamp=2026-11-01T20:45:00.000Z", "50"});
        assert(!app.storage_.message(room.id, "timestamp-presence-0"));
        peer.send(":server BATCH +timestampfull chathistory #room");
        for (int page = 0; page < 3; ++page) {
            const string batch = "advancing" + std::to_string(page);
            if (page)
                peer.send(":server BATCH +" + batch + " chathistory #room");
            for (int row = 0; row < 50; ++row) {
                const string millis =
                    row < 10 ? "00" + std::to_string(row) : "0" + std::to_string(row);
                peer.send("@batch=" + (page ? batch : string("timestampfull")) + ";msgid=adv-" +
                          std::to_string(page) + "-" + std::to_string(row) + ";time=2026-11-01T" +
                          std::to_string(20 - page) + ":30:00." + millis +
                          "Z :Other!u@h PRIVMSG #room :advancing timestamp page");
            }
            peer.send(":server BATCH -" + (page ? batch : string("timestampfull")));
            wait([&] {
                return app.storage_.message(room.id, "adv-" + std::to_string(page) + "-0")
                    .has_value();
            });
            peer.expect("CHATHISTORY",
                        {"BEFORE", "#room",
                         "timestamp=2026-11-01T" + std::to_string(20 - page) + ":30:00.001Z",
                         "50"});
            const string replay = batch + "tie";
            peer.send(":server BATCH +" + replay + " chathistory #room");
            peer.send("@batch=" + replay + ";msgid=adv-" + std::to_string(page) +
                      "-0;time=2026-11-01T" + std::to_string(20 - page) +
                      ":30:00.000Z :Other!u@h PRIVMSG #room :advancing timestamp page");
            peer.send("@batch=" + replay + ";msgid=sibling-" + std::to_string(page) +
                      ";time=2026-11-01T" + std::to_string(20 - page) +
                      ":30:00.000Z :Other!u@h PRIVMSG #room :boundary sibling");
            peer.send("@batch=" + replay + ";msgid=presence-" + std::to_string(page) +
                      ";time=2026-11-01T" + std::to_string(20 - page) +
                      ":30:00.000Z :Other!u@h JOIN #room");
            peer.send(":server BATCH -" + replay);
            wait([&] {
                return app.storage_.message(room.id, "sibling-" + std::to_string(page)).has_value();
            });
            assert(!app.storage_.message(room.id, "presence-" + std::to_string(page)));
            peer.expect("CHATHISTORY",
                        {"BEFORE", "#room",
                         "timestamp=2026-11-01T" + std::to_string(20 - page) + ":30:00.000Z",
                         "50"});
        }
        peer.send(":server BATCH +saturated chathistory #room");
        for (int i = 0; i < 50; ++i)
            peer.send("@batch=saturated;msgid=stamp-" + std::to_string(i) +
                      ";time=2026-11-01T17:00:00.000Z :Other!u@h PRIVMSG #room :equal time");
        peer.send(":server BATCH -saturated");
        wait([&] { return app.storage_.message(room.id, "stamp-0").has_value(); });
        peer.expect("CHATHISTORY", {"BEFORE", "#room", "timestamp=2026-11-01T17:00:00.001Z", "50"});
        peer.send(":server BATCH +saturatedrepeat chathistory #room");
        for (int i = 0; i < 50; ++i)
            peer.send("@batch=saturatedrepeat;msgid=stamp-" + std::to_string(i) +
                      ";time=2026-11-01T17:00:00.000Z :Other!u@h PRIVMSG #room :equal time");
        peer.send(":server BATCH -saturatedrepeat");
        wait([&] { return !room.loading; });
        assert(room.historyState.gaps.size() == 1 && !room.historyState.gaps.front().unavailable &&
               !room.historyState.beginning);
        peer.fence();
        peer.send(":server 005 Me MSGREFTYPES=msgid,timestamp :supported");
        wait([&] { return app.historyReferences_[server.name] == "msgid,timestamp"; });
        app.action({"history-gap", room.id, std::to_string(gap.id), {}});
        peer.expect("CHATHISTORY", {"BEFORE", "#room", "timestamp=2026-11-01T17:00:00.001Z", "50"});
        peer.send(":server BATCH +fill chathistory #room");
        peer.send("@batch=fill;msgid=cached-tail;time=2026-11-01T00:00:00.000Z "
                  ":Other!u@h PRIVMSG #room :cached transcript remains visible");
        peer.send("@batch=fill;msgid=middle;time=2026-11-01T12:00:00.000Z "
                  ":Other!u@h PRIVMSG #room :bridges the gap");
        peer.send(":server BATCH -fill");
        wait([&] { return !room.loading; });
        assert(room.historyState.gaps.empty() && room.messages.size() == 210 &&
               !room.historyState.beginning);
        app.storage_.loadHistoryState(restored);
        assert(restored.historyState.gaps.empty());
        // A canonical local edge is sent as a timestamp, but its owned BEFORE
        // still joins that edge. Interior wire IDs must advance the same gap.
        auto &localRoom = app.buffer(server.name, "LocalGap", "query");
        const auto retainLocal = [&](const string &id, const string &time) {
            Message row;
            row.id = id;
            row.time = time;
            row.timestamp = id == "gap-cached-older" ? 1793491200 : 1793577600;
            row.text = "same body";
            app.storage_.append(localRoom.id, row);
            localRoom.messages.push_back(row);
        };
        retainLocal("gap-cached-older", "2026-11-01T00:00:00.000000001Z");
        retainLocal("local:gap-newer", "2026-11-02T00:00:00.000000009Z");
        localRoom.historyState.oldest = {localRoom.messages.front().id,
                                         localRoom.messages.front().time};
        localRoom.historyState.newest = {localRoom.messages.back().id,
                                         localRoom.messages.back().time};
        localRoom.historyState.gaps.push_back(
            {0, localRoom.historyState.oldest, localRoom.historyState.newest, false});
        app.storage_.saveHistoryState(localRoom);
        const auto localGap = localRoom.historyState.gaps.front();
        app.action({"history-gap", localRoom.id, std::to_string(localGap.id), {}});
        peer.expect("CHATHISTORY",
                    {"BEFORE", "LocalGap", "timestamp=2026-11-02T00:00:00.001Z", "50"});
        peer.send(":server BATCH +localinterior chathistory LocalGap");
        for (const auto &id : {"gap-wire-a", "gap-wire-b"})
            peer.send("@batch=localinterior;msgid=" + string(id) +
                      ";time=2026-11-01T12:00:00.000000007Z "
                      ":Other!u@h PRIVMSG LocalGap :same body");
        peer.send(":server BATCH -localinterior");
        wait([&] { return app.storage_.message(localRoom.id, "gap-wire-a").has_value(); });
        assert(localRoom.historyState.gaps.size() == 1 &&
               localRoom.historyState.gaps.front().id == localGap.id &&
               localRoom.historyState.gaps.front().newer.id == "gap-wire-a");
        peer.expect("CHATHISTORY", {"BEFORE", "LocalGap", "msgid=gap-wire-a", "50"});
        // Repeating that page inserts nothing and must not start another wave.
        peer.send(":server BATCH +localrepeat chathistory LocalGap");
        for (const auto &id : {"gap-wire-a", "gap-wire-b"})
            peer.send("@batch=localrepeat;msgid=" + string(id) +
                      ";time=2026-11-01T12:00:00.000000007Z "
                      ":Other!u@h PRIVMSG LocalGap :same body");
        peer.send(":server BATCH -localrepeat");
        wait([&] { return !localRoom.loading; });
        peer.fence();
        assert(localRoom.messages.size() == 4);
        localRoom.messages.clear(); // Replay must also deduplicate unloaded durable rows.
        app.action({"history-gap", localRoom.id, std::to_string(localGap.id), {}});
        peer.expect("CHATHISTORY", {"BEFORE", "LocalGap", "msgid=gap-wire-a", "50"});
        peer.send(":server BATCH +localcomplete chathistory LocalGap");
        peer.send("@batch=localcomplete;msgid=gap-cached-older;"
                  "time=2026-11-01T00:00:00.000000001Z "
                  ":Other!u@h PRIVMSG LocalGap :same body");
        for (const auto &id : {"gap-wire-a", "gap-wire-b"})
            peer.send("@batch=localcomplete;msgid=" + string(id) +
                      ";time=2026-11-01T12:00:00.000000007Z "
                      ":Other!u@h PRIVMSG LocalGap :same body");
        peer.send(":server BATCH -localcomplete");
        wait([&] { return !localRoom.loading; });
        assert(localRoom.historyState.gaps.empty());
        Storage localReopened;
        const auto localRows = localReopened.history(localRoom.id, -1);
        assert(localRows.size() == 4);
        for (const auto &id : {"gap-wire-a", "gap-wire-b"})
            assert(std::count_if(localRows.begin(), localRows.end(), [&](const auto &row) {
                       return row.id == id && row.time == "2026-11-01T12:00:00.000000007Z";
                   }) == 1);
        Buffer localRestored = localRoom;
        localRestored.historyState = {};
        localReopened.loadHistoryState(localRestored);
        assert(localRestored.historyState.gaps.empty());

        // Replay a saved gap's upper millisecond before stepping below it:
        // unseen siblings at its canonical newer edge must remain enumerable.
        const auto repeatUpperBoundary = [&](const string &id, const string &batch) {
            wait([&] {
                return std::any_of(
                    app.historyPages_.begin(), app.historyPages_.end(), [&](const auto &entry) {
                        return entry.second.buffer == localRoom.id &&
                               entry.second.request.first.id.empty() &&
                               entry.second.request.first.time == "2026-11-01T12:00:00.000000007Z";
                    });
            });
            peer.expect("CHATHISTORY",
                        {"BEFORE", "LocalGap", "timestamp=2026-11-01T12:00:00.000Z", "50"});
            peer.send(":server BATCH +" + batch + " chathistory LocalGap");
            peer.send("@batch=" + batch + ";msgid=" + id +
                      ";time=2026-11-01T12:00:00.000000007Z "
                      ":Other!u@h PRIVMSG LocalGap :same body");
            peer.send(":server BATCH -" + batch);
        };
        localRoom.historyState.gaps.push_back({0,
                                               localRoom.historyState.oldest,
                                               {"gap-wire-a", "2026-11-01T12:00:00.000000007Z"},
                                               false});
        app.storage_.saveHistoryState(localRoom);
        peer.send(":server 005 Me MSGREFTYPES=timestamp :supported");
        wait([&] { return app.historyReferences_[server.name] == "timestamp"; });
        app.action({"history-gap",
                    localRoom.id,
                    std::to_string(localRoom.historyState.gaps.front().id),
                    {}});
        peer.expect("CHATHISTORY",
                    {"BEFORE", "LocalGap", "timestamp=2026-11-01T12:00:00.001Z", "50"});
        peer.send(":server BATCH +localequal chathistory LocalGap");
        peer.send("@batch=localequal;msgid=gap-wire-c;"
                  "time=2026-11-01T12:00:00.000000007Z "
                  ":Other!u@h PRIVMSG LocalGap :same body");
        peer.send(":server BATCH -localequal");
        repeatUpperBoundary("gap-wire-c", "localequalrepeat");
        wait([&] { return !localRoom.loading; });
        assert(app.storage_.message(localRoom.id, "gap-wire-c").has_value() &&
               localRoom.historyState.gaps.size() == 1);
        peer.fence(); // No identical effective BEFORE may precede this PONG.
        peer.send(":server 005 Me MSGREFTYPES=msgid,timestamp :supported");
        wait([&] { return app.historyReferences_[server.name] == "msgid,timestamp"; });
        // Runtime msgid rejection has the same effective no-progress rule as
        // advertised timestamp-only support, and updates the shared policy.
        app.action({"history-gap",
                    localRoom.id,
                    std::to_string(localRoom.historyState.gaps.front().id),
                    {}});
        peer.expect("CHATHISTORY", {"BEFORE", "LocalGap", "msgid=gap-wire-c", "50"});
        peer.send(":server FAIL CHATHISTORY INVALID_MSGREFTYPE LocalGap :use timestamp");
        peer.expect("CHATHISTORY",
                    {"BEFORE", "LocalGap", "timestamp=2026-11-01T12:00:00.001Z", "50"});
        peer.send(":server BATCH +localfallback chathistory LocalGap");
        peer.send("@batch=localfallback;msgid=gap-wire-d;"
                  "time=2026-11-01T12:00:00.000000007Z "
                  ":Other!u@h PRIVMSG LocalGap :same body");
        peer.send(":server BATCH -localfallback");
        repeatUpperBoundary("gap-wire-d", "localfallbackolder");
        wait([&] { return !localRoom.loading; });
        assert(app.storage_.message(localRoom.id, "gap-wire-d").has_value());
        peer.fence();
        app.action({"history-gap",
                    localRoom.id,
                    std::to_string(localRoom.historyState.gaps.front().id),
                    {}});
        peer.expect("CHATHISTORY",
                    {"BEFORE", "LocalGap", "timestamp=2026-11-01T12:00:00.001Z", "50"});
        peer.send(":server BATCH +localfallbackrepeat chathistory LocalGap");
        peer.send("@batch=localfallbackrepeat;msgid=gap-wire-d;"
                  "time=2026-11-01T12:00:00.000000007Z "
                  ":Other!u@h PRIVMSG LocalGap :same body");
        peer.send(":server BATCH -localfallbackrepeat");
        repeatUpperBoundary("gap-wire-d", "localfallbackrepeatolder");
        wait([&] { return !localRoom.loading; });
        peer.fence();
        peer.send(":server 005 Me MSGREFTYPES=msgid,timestamp :supported");
        wait([&] { return app.historyReferences_[server.name] == "msgid,timestamp"; });
        // Gap identity alone is insufficient: timestamp admission must still
        // refer to the unchanged canonical edge, even for equal-time edges.
        for (int mismatch = 0; mismatch < 3; ++mismatch) {
            localRoom.historyState.gaps = {
                {0,
                 {"gap-cached-older", "2026-11-01T00:00:00.000000001Z"},
                 {"local:current-edge", "2026-11-02T00:00:00.000000009Z"},
                 false}};
            app.storage_.saveHistoryState(localRoom);
            const auto owned = localRoom.historyState.gaps.front();
            Application::HistoryPage stale;
            stale.server = server.name;
            stale.buffer = localRoom.id;
            stale.gapId = mismatch == 0 ? owned.id + 1 : owned.id;
            stale.gapBoundary = mismatch == 2 ? HistoryCursor{} : owned.newer;
            if (mismatch == 1)
                stale.gapBoundary.id = "local:stale-edge";
            stale.request.direction = HistoryDirection::Before;
            stale.request.first.time = owned.newer.time;
            Event interior;
            interior.type = "message";
            interior.server = server.name;
            interior.target = localRoom.target;
            interior.nick = "Other";
            interior.id = "unowned-interior-" + std::to_string(mismatch);
            interior.time = "2026-11-01T18:00:00.000000005Z";
            interior.timestamp = 1793556000;
            interior.text = "interior is not continuity proof";
            interior.history = true;
            stale.events.push_back(interior);
            Event boundary;
            boundary.tags = {{"direction", "before"},
                             {"count", "1"},
                             {"limit", "50"},
                             {"ref-type", "timestamp"},
                             {"oldest-id", interior.id},
                             {"newest-id", interior.id},
                             {"oldest-time", interior.time},
                             {"newest-time", interior.time}};
            assert(!app.applyHistoryPage(stale, boundary));
            assert(localRoom.historyState.gaps.size() == 1 &&
                   localRoom.historyState.gaps.front().id == owned.id &&
                   localRoom.historyState.gaps.front().newer == owned.newer);
        }
        auto &startupActive = app.buffer(server.name, "#startup-active");
        auto &startupOther = app.buffer(server.name, "#startup-other");
        for (auto *target : {&startupActive, &startupOther}) {
            target->joined = true;
            target->historyState.oldest = {"startup-old", "2026-11-01T00:00:00.000Z"};
            target->historyState.newest = {"startup-new", "2026-11-01T04:00:00.000Z"};
            target->historyState.gaps = {
                {0,
                 {"blocked-old", "2026-11-01T04:30:00.000Z"},
                 {"blocked-new", "2026-11-01T05:00:00.000Z"},
                 false},
                {0, target->historyState.oldest, target->historyState.newest, false},
                {0,
                 {"overlap-old", "2026-11-01T01:00:00.000Z"},
                 {"overlap-new", "2026-11-01T03:00:00.000Z"},
                 false},
                {0,
                 {"unavailable-old", "2026-10-30T00:00:00.000Z"},
                 {"unavailable-new", "2026-10-31T00:00:00.000Z"},
                 true}};
            target->historyState.newest = {"blocked-new", "2026-11-01T05:00:00.000Z"};
            app.storage_.saveHistoryState(*target);
            target->historyState = {};
            app.storage_.loadHistoryState(*target);
        }
        auto &startupSession = app.historySessions_.at(server.name);
        startupSession.advertised.clear();
        for (const auto &[id, target] : app.model.buffers)
            if (id != startupActive.id && id != startupOther.id)
                startupSession.refused.insert(id);
        app.model.activeBuffer = startupActive.id;
        app.planHistory(server.name);
        app.scheduleHistory();
        for (auto *target : {&startupActive, &startupOther}) {
            peer.expect("CHATHISTORY", {"BEFORE", target->target, "msgid=blocked-new", "50"});
            const string blocked = target == &startupActive ? "blockedactive" : "blockedother";
            peer.send(":server BATCH +" + blocked + " chathistory " + target->target);
            peer.send(":server BATCH -" + blocked);
            wait([&] {
                return std::any_of(target->historyState.gaps.begin(),
                                   target->historyState.gaps.end(), [](const auto &gap) {
                                       return gap.newer.id == "blocked-new" && gap.unavailable;
                                   });
            });
            assert(!target->historyState.beginning);
            peer.expect("CHATHISTORY", {"BEFORE", target->target, "msgid=startup-new", "50"});
            const string batch = target == &startupActive ? "startupactive" : "startupother";
            peer.send(":server BATCH +" + batch + " chathistory " + target->target);
            peer.send("@batch=" + batch +
                      ";msgid=startup-old;time=2026-11-01T00:00:00.000Z "
                      ":Other!u@h PRIVMSG " +
                      target->target + " :recovered old edge");
            peer.send("@batch=" + batch +
                      ";msgid=startup-middle;time=2026-11-01T02:00:00.000Z "
                      ":Other!u@h PRIVMSG " +
                      target->target + " :recovered middle");
            peer.send(":server BATCH -" + batch);
            wait([&] { return app.storage_.message(target->id, "startup-middle").has_value(); });
            assert(target->historyState.gaps.size() == 2 &&
                   std::all_of(target->historyState.gaps.begin(), target->historyState.gaps.end(),
                               [](const auto &gap) { return gap.unavailable; }));
            Buffer durable = *target;
            durable.historyState = {};
            app.storage_.loadHistoryState(durable);
            assert(durable.historyState.gaps.size() == 2 &&
                   std::all_of(durable.historyState.gaps.begin(), durable.historyState.gaps.end(),
                               [](const auto &gap) { return gap.unavailable; }));
        }
        peer.fence();
        startupSession.refused.clear();
        app.model.activeBuffer = viewed.id;
        // Failed correlated pages discard partial data and never alter discovery proof.
        app.requestHistory(room, "cached-tail", false);
        peer.expect("CHATHISTORY", {"BEFORE", "#room", "msgid=cached-tail", "50"});
        peer.send(":server BATCH +partial chathistory #room");
        peer.send("@batch=partial;msgid=must-not-commit;time=2026-10-31T12:00:00.000Z "
                  ":Other!u@h PRIVMSG #room :partial result");
        peer.send(":server FAIL CHATHISTORY INVALID_PARAMS #room :page rejected");
        wait([&] { return !room.loading; });
        assert(!app.storage_.message(room.id, "must-not-commit").has_value());
        assert(std::none_of(room.messages.begin(), room.messages.end(),
                            [](const auto &m) { return m.id == "must-not-commit"; }));
        assert(app.storage_.historyDiscovery(server.name).watermark == "2026-11-02T04:00:00.000Z");
        app.requestHistory(room, "cached-tail", false);
        peer.expect("CHATHISTORY", {"BEFORE", "#room", "msgid=cached-tail", "50"});
        assert(!app.historyPages_.empty());
        const string staleLabel = app.historyPages_.begin()->first;
        peer.send(":server BATCH +cancelled chathistory #room");
        peer.send("@batch=cancelled;msgid=cancelled-row;time=2026-10-31T11:00:00.000Z "
                  ":Other!u@h PRIVMSG #room :cancelled session");
        peer.fence();
        drain();
        assert(room.loading && !app.storage_.message(room.id, "cancelled-row").has_value());
        Event disconnected;
        disconnected.type = "state";
        disconnected.server = server.name;
        disconnected.text = "Disconnected";
        app.reduce(disconnected);
        assert(app.historyPages_.empty() && app.activeHistory_.empty() &&
               app.initialHistory_.empty() && app.historySessions_.empty());
        for (const auto &[id, b] : app.model.buffers)
            if (b.server == server.name)
                assert(!b.loading && b.initialHistorySync == HistorySyncState::Idle);
        Event staleEnd;
        staleEnd.type = "history_end";
        staleEnd.server = server.name;
        staleEnd.target = room.target;
        staleEnd.label = staleLabel;
        staleEnd.tags = {{"direction", "before"}, {"count", "1"}, {"end", "1"}};
        app.reduce(staleEnd);
        assert(!app.storage_.message(room.id, "cancelled-row").has_value() &&
               app.historyPages_.empty());
        assert(app.storage_.historyDiscovery(server.name).watermark == "2026-11-02T04:00:00.000Z");
    }
    static void onboardingAndLocalData() {
        namespace fs = std::filesystem;
        const auto config = fs::path(std::getenv("XDG_CONFIG_HOME")) / "blastirc";
        const auto profile = config / "config.toml";
        {
            RenameDrainPeer peer;
            Application app(true);
            assert(app.model.firstRun && app.model.servers.empty() && app.model.buffers.empty());
            bool excluded = false;
            try {
                Application concurrent(true);
            } catch (const std::runtime_error &error) {
                excluded = std::string_view(error.what()).find("already using") != string::npos;
            }
            assert(excluded);
            const auto setup = [&](std::string_view type) {
                const auto request = ++app.model.settingsSaveRequest;
                app.model.actions.push_back({string(type), {}, {}, {}, request});
                app.tick(app.model.now + .01);
                assert(app.model.settingsSaveResult.requestId == request);
                return app.model.settingsSaveResult.success;
            };
            ConnectionSetup draft;
            draft.server.name = "onboarding-demo";
            draft.server.host = "127.0.0.1";
            draft.server.port = peer.port;
            draft.server.tls = false;
            draft.identity.emplace();
            draft.identity->nick = "Nova";
            draft.identity->username = "nova";
            fs::create_directory(profile);
            app.model.connectionSetup = draft;
            assert(!setup("setup-connect") && app.model.firstRun && app.clients_.empty() &&
                   app.model.servers.empty());
            fs::remove(profile);
            assert(setup("setup-offline") && !app.model.firstRun && fs::is_regular_file(profile));
            assert(app.model.servers.empty() && app.clients_.empty() && app.model.buffers.empty());
            app.model.connectionSetup = draft;
            assert(setup("setup-connect") && app.model.onboardingNetwork == draft.server.name);
            const auto &server = draft.server.name;
            const auto serverLog = server + "/*server*";
            assert(app.model.activeBuffer == serverLog);
            peer.accept();
            peer.expect("CAP", {"LS", "302"});
            peer.send(":irc.demo CAP * LS :");
            peer.expect("NICK", {"Nova"});
            peer.expect("USER", {"nova", "0", "*", "BlastIRC"});
            peer.expect("CAP", {"END"});
            peer.send(":irc.demo 001 Nova_ :Welcome");
            peer.send(":irc.demo 376 Nova_ :End of MOTD");
            const auto frame = [&] {
                peer.fence();
                app.tick(app.model.now + .01);
            };
            frame();
            auto &net = app.model.networks.at(server);
            assert(net.state == "Ready" && net.nick == "Nova_");
            app.action({"onboarding-join", server, "#blocked", {}});
            peer.expect("JOIN", {"#blocked"});
            assert(app.model.activeBuffer == serverLog && net.firstChannel == "#blocked");
            peer.send(":irc.demo 473 Nova_ #blocked :Invite only");
            frame();
            assert(app.model.activeBuffer == serverLog && net.firstChannel.empty() &&
                   net.firstChannelError.find("Invite only") != string::npos &&
                   app.model.servers.front().channels.empty());
            app.action({"onboarding-join", server, "#first", {}});
            peer.expect("JOIN", {"#first"});
            peer.send(":Nova_!test@localhost JOIN :#first");
            peer.expect("WHO", {"#first"});
            frame();
            const auto room = server + "/#first";
            assert(app.model.activeBuffer == room && app.model.buffers.at(room).joined &&
                   app.model.servers.front().channels == vector<string>{"#first"});
            auto &chat = app.model.buffers.at(room);
            chat.draft = "Unsent telescope notes";
            Message entry;
            entry.id = "retained-chat";
            entry.text = "First light";
            entry.timestamp =
                std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
            app.insert(chat, entry);
            const auto clear = [&](std::string_view category) {
                const auto request = ++app.model.settingsSaveRequest;
                app.model.actions.push_back(
                    {"clear-local-data", {}, string(category), {}, request});
                app.tick(app.model.now + .01);
                assert(app.model.settingsSaveResult.requestId == request &&
                       app.model.settingsSaveResult.success);
            };
            clear("logs");
            assert(app.model.buffers.at(serverLog).messages.empty() &&
                   app.storage_.message(room, entry.id) && !chat.draft.empty() && chat.joined);
            app.model.onboardingNetwork = server;
            app.model.activeBuffer = serverLog;
            app.action({"onboarding-join", server, "#late", {}});
            peer.expect("JOIN", {"#late"});
            app.model.onboardingNetwork.clear(); // The user explicitly opened the server log.
            peer.send(":Nova_!test@localhost JOIN :#late");
            peer.expect("WHO", {"#late"});
            frame();
            assert(app.model.activeBuffer == serverLog &&
                   app.model.buffers.at(server + "/#late").joined);
            auto &log = app.model.buffers.at(serverLog);
            auto logEntry = entry;
            logEntry.id = "retained-log";
            assert(app.insert(log, logEntry));
            clear("history");
            assert(!app.storage_.message(room, entry.id) &&
                   app.storage_.message(serverLog, logEntry.id) && !chat.draft.empty() &&
                   net.automaticHistoryPaused && app.historySessions_.empty());
            assert(app.insert(chat, entry));
            clear("connections");
            assert(app.clients_.empty() && app.model.servers.empty() && !fs::exists(profile) &&
                   app.storage_.message(room, entry.id) && !chat.draft.empty() && !chat.joined);
            clear("drafts");
            assert(chat.draft.empty() && app.storage_.message(room, entry.id));
            app.model.settings.scale = 1.8;
            app.model.settings.retentionDays = 0;
            app.model.settings.maxMessages = 200000;
            clear("preferences");
            assert(app.model.settings.scale == defaultSettings().scale &&
                   app.model.settings.retentionDays == 0 &&
                   app.model.settings.maxMessages == 200000 &&
                   app.storage_.message(room, entry.id));
            clear("all");
            assert(app.model.quit && !app.save() && !fs::exists(profile));
        }
        {
            Application reopened;
            assert(reopened.model.firstRun && reopened.model.servers.empty() &&
                   reopened.model.buffers.empty() && !fs::exists(profile));
            reopened.model.identities.emplace_back().name = "standalone";
            assert(reopened.save() && !reopened.model.firstRun);
            Model stored;
            reopened.storage_.load(stored);
            assert(!stored.firstRun && stored.servers.empty() && stored.identities.size() == 1 &&
                   stored.identities.front().name == "standalone");
            reopened.action({"clear-local-data", {}, "connections", {}});
            assert(!fs::exists(profile));
        }
    }

    static void sojuCertificateApproval() {
        namespace fs = std::filesystem;
        RenameDrainPeer peer;
        Application app(true);
        auto &account = app.model.servers.emplace_back();
        account.name = "trust-account";
        account.host = "127.0.0.1";
        account.port = peer.port;
        account.bouncer = "soju";
        account.sojuAccount = true;
        const auto accountName = account.name;
        auto &child = app.model.servers.emplace_back();
        child.name = "trust-child";
        child.sojuParent = accountName;
        child.sojuNetworkId = "remote";
        child.bouncer = "soju:remote";
        app.model.identities.emplace_back();
        const string digest(64, 'a');
        Event failure;
        failure.type = "state";
        failure.server = child.name;
        failure.text = "Failed";
        failure.tags = {{"tls-host", "127.0.0.1"},
                        {"tls-port", std::to_string(peer.port)},
                        {"tls-sha256", digest}};
        app.reduce(failure);
        Action trust{"trust-certificate",
                     child.name,
                     digest,
                     {},
                     app.model.networks.at(child.name).sessionGeneration};
        app.reduce(failure);
        app.action(trust);
        assert(app.clients_.empty() && !app.model.servers.front().trustedCertificate);
        ++trust.requestId;
        const auto profile = fs::path(std::getenv("XDG_CONFIG_HOME")) / "blastirc" / "config.toml";
        assert(fs::create_directory(profile));
        app.action(trust);
        assert(app.clients_.empty() && !app.model.servers.front().trustedCertificate &&
               app.model.networks.at(child.name).certificateChallenge);
        fs::remove(profile);
        app.action(trust);
        assert(app.client(accountName) && !app.client(child.name));
        Model reloaded;
        app.storage_.load(reloaded);
        assert(reloaded.servers.size() == 2 && reloaded.servers[0].trustedCertificate &&
               reloaded.servers[0].trustedCertificate->sha256 == digest &&
               !reloaded.servers[1].trustedCertificate);
        app.action({"clear-local-data", {}, "connections", {}});
        assert(!fs::exists(profile));
    }

    static void recentInsertTextActions() {
        namespace fs = std::filesystem;
        const auto file = fs::path(std::getenv("XDG_CONFIG_HOME")) / "blastirc" / "settings.toml";
        {
            Application app;
            const auto remember = [&](string id) {
                app.model.actions.push_back({"remember-insert-text", {}, std::move(id), {}});
                app.dispatchActions();
            };
            for (const auto *invalid : {"a private draft", "★", ":Shrug:", "U+26a5", "U+02605"})
                remember(invalid);
            remember(":" + string(80, 'a') + ":");
            assert(app.model.settings.recentInsertText.empty() && !fs::exists(file));

            for (const auto *id : {":one:", ":two:", ":three:", ":four:", ":five:", ":six:",
                                   ":seven:", ":eight:", "U+2605", ":four:"})
                remember(id);
            const vector<string> expected{":four:", "U+2605", ":eight:", ":seven:", ":six:",
                                          ":five:", ":three:", ":two:"};
            assert(app.model.settings.recentInsertText == expected);
            Model restored;
            app.storage_.load(restored);
            assert(restored.settings.recentInsertText == expected);

            fs::last_write_time(file, fs::file_time_type::clock::now() - std::chrono::hours(1));
            const auto previous = fs::last_write_time(file);
            remember(":four:");
            assert(fs::last_write_time(file) == previous);
        }
        const string badConfig = "[presentation";
        std::ofstream(file) << badConfig;
        {
            Application app;
            app.model.actions.push_back({"remember-insert-text", {}, ":shrug:", {}});
            app.dispatchActions();
            assert(app.model.settings.recentInsertText == vector<string>{":shrug:"});
        }
        std::ifstream input(file);
        assert(string(std::istreambuf_iterator<char>(input), {}) == badConfig);
        fs::remove(file);
    }

    static void desktopLinkAndAway() {
        RenameDrainPeer peer;
        peer.context = "desktopLinkAndAway";
        Application app;
        app.model = Model{};
        app.savingAllowed_ = false;
        Identity identity;
        identity.nick = "Me";
        ServerConfig server;
        server.name = "desktop-link";
        server.host = "127.0.0.1";
        server.port = peer.port;
        server.tls = false;
        app.model.identities = {identity};
        app.model.servers = {server};
        app.model.settings.idleAwayMinutes = 1;
        app.model.settings.checkReleases = true;
        app.model.settings.showTrayIcon = false;
        app.model.settings.activityPreviews = true;
        app.storage_.saveSettings(app.model.settings);
        Model loaded;
        app.storage_.load(loaded);
        assert(loaded.settings.idleAwayMinutes == 1 && loaded.settings.checkReleases);
        assert(!loaded.settings.showTrayIcon && loaded.settings.activityPreviews);

        app.action({"open-irc-link", server.name,
                    "irc://127.0.0.1:" + std::to_string(peer.port) + "/%23dock,#other", {}});
        peer.accept();
        peer.expect("CAP", {"LS", "302"});
        peer.send(":server CAP * LS :");
        peer.expect("NICK", {identity.nick});
        peer.expect("USER", {identity.username, "0", "*", identity.realname});
        peer.expect("CAP", {"END"});
        peer.send(":server 001 Me :Welcome");
        peer.send(":server 376 Me :End of MOTD");
        peer.fence();
        app.drainClients(Application::EventClock::time_point::max());
        peer.expect("JOIN", {"#dock"});
        peer.expect("JOIN", {"#other"});
        assert(app.model.activeBuffer == server.name + "/#dock");

        const auto idle = [&](bool value) {
            app.action({"desktop-idle", {}, value ? "idle" : "active", {}});
        };
        auto &serverBuffer = app.model.buffers.at(server.name + "/*server*");
        idle(true);
        peer.expect("AWAY", {"Idle on desktop"});
        idle(false);
        peer.expect("AWAY", {});

        idle(true);
        peer.expect("AWAY", {"Idle on desktop"});
        app.command(serverBuffer, "/raw AWAY :Out for lunch");
        peer.expect("AWAY", {"Out for lunch"});
        idle(false);
        idle(true);
        peer.fence();
        app.command(serverBuffer, "/away");
        peer.expect("AWAY", {});
        idle(false);
        peer.fence();
        idle(true);
        peer.expect("AWAY", {"Idle on desktop"});
        app.model.settings.idleAwayMinutes = 0;
        idle(false);
        peer.expect("AWAY", {});

        app.disconnect(server.name);
        RenameDrainPeer pinnedPeer;
        auto pinned = server;
        pinned.name = "pinned";
        pinned.port = pinnedPeer.port;
        pinned.tls = true;
        pinned.trustedCertificate = TlsCertificate{pinned.host, pinned.port, string(64, 'a')};
        app.model.servers.push_back(pinned);
        irc::saveSts(server.host, pinned.port, 60);
        app.model.actions.push_back({"open-irc-link", server.name,
                                     "irc://127.0.0.1:" + std::to_string(peer.port) + "/#dock", {}});
        app.dispatchActions();
        assert(!app.client(server.name) && app.model.status.find("saved certificate") != string::npos);
        assert(app.model.servers.back().trustedCertificate->sha256 == string(64, 'a'));
    }

    static void run() {
        smartPresenceAfterRestart();
        onboardingAndLocalData();
        sojuCertificateApproval();
        localHistorySkipsProvisionalWindowEdge();
        retainedHistoryCursors();
        preloadActiveScrollback();
        preloadResumesWhenCacheHasRoom();
        commandArgumentContext();
        repeatSearch();
        retainedSearchJump();
        correlatedSearchHistory();
        appOriginAfterSwitch();
        unlabeledChannelToolsLifecycle("reopen-before-324");
        unlabeledChannelToolsLifecycle("closed-324-before-329");
        unlabeledChannelToolsLifecycle("closed-mid-ban-with-mode-reopen");
        localOriginErrors();
        closedQueuedCommandOrigin();
        connectionActionRouting();
        networkStatusErrors();
        sojuHierarchy();
        globalRead();
        durableGlobalRead();
        visibleReadBoundary();
        queryRenameReadMarker();
        historyReadyWithoutIsupport();
        zncReconnectPlaybackCursor();
        historyRenameContinuity();
        historyMutationTargetsAreNotPageCoverage();
        latestGapCanonicalPrimaryOverlap();
        latestGapUsesContentBoundary();
        presenceOnlyLatestFindsContentSeam();
        prunedHistoryCannotReproveEndpoints();
        sparseAroundRollbackPreservesLoadedWindow();
        historyWriterRollback();
        sameTimestampLatestThenOwnedBefore();
        textReactionAnnotations();
        idlessReplayReusesUnloadedServerRow();
        startupHistoryEcho();
        sameTimestampCanonicalContextAndConfirmedOverlap();
        sameTimestampRankReconciliationRollback();
        unknownTimeAroundPreservesNativeOrder();
        historyReconciliationPreservesUnrelatedGhostPositions();
        materializedOwnHistoryKeepsConfirmedNativeNeighbors();
        mixedTimeOwnConfirmation();
        lateLiveChronology();
        effectiveOrderingChronology();
        historyWavePlanning();
        historyBackfillCheckpoints();
        saturatedDiscoveryFailsSafely();
        discoveredLatestHistory();
        sojuReconnectCatalog();
        sendDuringOtherChannelHistory();
        sendStatuses();
        metadataStartup();
        avatars();
        userProfiles();
        messageRevisions();
        truthfulActivity();
        caseMappingFacts();
        foolPolicy();
        retainedMentions();
        chatControls();
        chatActivityPins();
        presenceInheritance();
        renameDuringDisconnect(false);
        renameDuringDisconnect(true);
        Application app;
        app.model = Model{};
        app.messageCount_ = 0;
        app.activity_.clear();
        app.model.now = 100;
        // Fixed server timestamps exercise reduction, not wall-clock retention.
        app.model.settings.retentionDays = 0;
        app.storage_.prune(app.model.settings);
        app.model.networks["test"].nick = "Me";
        auto &room = app.buffer("test", "#[Room]");
        app.model.activeBuffer = room.id;
        assert(&room == &app.buffer("test", "#{room}"));

        Event old;
        old.type = "message";
        old.server = "test";
        old.target = "#[Room]";
        old.nick = "Other";
        old.text = "untimed playback";
        old.id = "history-1";
        old.history = true;
        app.reduce(old);
        assert(room.messages.size() == 1 && room.messages.front().timestamp == 0);
        assert(app.model.effects.empty());
        app.reduce(old);
        assert(room.messages.size() == 1);

        Event send;
        send.type = "message";
        send.server = "test";
        send.target = "#[Room]";
        send.nick = "Me";
        send.text = "hello";
        send.id = "wire-local";
        send.label = "unique-label";
        send.reply = old.id;
        send.own = true;
        send.tags["pending"] = "1";
        app.reduce(send);
        assert(room.messages.size() == 2 && room.messages.back().pending);
        assert(room.messages.back().id.starts_with("local:"));
        room.messages.back().reactions["+1"] = {"Other"};
        room.messages.back().pending =
            false; // One-second timeout must not break late ack matching.
        app.store(room, room.messages.back(), true);
        room.readMarker = "local:" + room.messages.back().id;
        room.unread = 0;
        app.model.now = 102;
        Event echo = send;
        echo.tags.clear();
        echo.id = "server-message-id";
        echo.timestamp = 1770000000;
        echo.time = "2026-02-02T02:40:00Z";
        app.reduce(echo);
        assert(room.messages.size() == 2 && room.messages.back().id == echo.id);
        assert(!room.messages.back().pending && room.messages.back().timestamp == echo.timestamp);
        assert(room.readMarker == echo.time && room.unread == 0);
        auto durable = app.storage_.history(room.id, 200);
        assert(std::count_if(durable.begin(), durable.end(),
                             [](const auto &m) { return m.label == "unique-label"; }) == 1);
        const auto canonical = std::find_if(durable.begin(), durable.end(), [](const auto &m) {
            return m.label == "unique-label";
        });
        assert(canonical->id == echo.id && canonical->text == send.text &&
               canonical->reply == send.reply && canonical->time == echo.time &&
               canonical->timestamp == echo.timestamp && canonical->own && !canonical->pending &&
               canonical->reactions == room.messages.back().reactions);
        assert(canonical->reactions.at("+1") == vector<string>{"Other"});
        app.reduce(echo);
        assert(room.messages.size() == 2);

        // Timestamp-only bouncers keep opaque msgids, including on disk-loaded rows.
        Buffer cached;
        cached.id = "history/#cached";
        cached.server = "history";
        Message historyMessage;
        historyMessage.id = "2026-11-04T12:00:00Z";
        historyMessage.time = "2026-11-04T12:00:00.123Z";
        historyMessage.timestamp = 1793793600;
        app.storage_.append(cached.id, historyMessage);
        cached.messages.push_back(*app.storage_.message(cached.id, historyMessage.id));
        app.reviseMessages(cached);
        Event references;
        references.type = "network";
        references.server = cached.server;
        references.tags = {{"kind", "isupport"}, {"MSGREFTYPES", "timestamp"}};
        app.reduce(references);
        assert(app.historyCursor(cached, historyMessage.id) ==
               "timestamp=2026-11-04T12:00:00.123Z");
        assert(app.historyCursor(cached, "msgid=" + historyMessage.id) ==
               "timestamp=2026-11-04T12:00:00.123Z");
        assert(app.historyCursor(cached, "timestamp=2026-11-04T12:00:00.456Z") ==
               "timestamp=2026-11-04T12:00:00.456Z");
        assert(app.historyCursor(cached, "unknown-id") == "msgid=unknown-id");
        cached.messages.front().time.clear();
        assert(app.historyCursor(cached, historyMessage.id) == "msgid=" + historyMessage.id);
        cached.messages.front().time = historyMessage.time;
        references.tags["MSGREFTYPES"] = "timestamp,msgid";
        app.reduce(references);
        assert(app.historyCursor(cached, historyMessage.id) == "msgid=" + historyMessage.id);
        references.tags.erase("MSGREFTYPES");
        references.tags["-MSGREFTYPES"] = "";
        app.reduce(references);
        assert(app.historyCursor(cached, historyMessage.id) == "msgid=" + historyMessage.id);
        // Native ZNC playback uses timestamp cursors even without CHATHISTORY.
        ServerConfig znc;
        znc.name = "znc";
        znc.bouncer = "znc";
        app.model.servers.push_back(znc);
        auto &zncRoom = app.buffer(znc.name, "#playback");
        historyMessage.id = "opaque-znc-id";
        zncRoom.messages.push_back(historyMessage);
        app.reviseMessages(zncRoom);
        app.clients_[znc.name] = std::make_unique<NetworkClient>(znc, Identity{});
        app.requestHistory(zncRoom, "", true);
        assert(!zncRoom.loading && zncRoom.initialHistorySync == HistorySyncState::Idle);
        Event nativeCaps;
        nativeCaps.type = "caps";
        nativeCaps.server = znc.name;
        nativeCaps.params = {"znc.in/playback"};
        app.model.networks[znc.name].state = "Ready";
        zncRoom.joined = true;
        app.reduce(nativeCaps);
        assert(app.historyCursor(zncRoom, historyMessage.id) == "timestamp=" + historyMessage.time);
        app.requestHistory(zncRoom, "", true);
        assert(!zncRoom.loading && zncRoom.initialHistorySync == HistorySyncState::Queued);
        assert(zncRoom.historyState.gaps.empty()); // Native playback is not TARGETS discovery.
        app.clients_.erase(znc.name);              // This admission check never starts a transport.

        // 005 events are complete current snapshots, including token removals.
        Event support;
        support.type = "network";
        support.server = "support";
        support.tags = {{"kind", "isupport"},
                        {"CASEMAPPING", "ascii"},
                        {"CHANTYPES", "!"},
                        {"PREFIX", "(ov)!+"},
                        {"CHANMODES", "b,k,l,imnpst"},
                        {"CLIENTTAGDENY", "reply,draft/react"}};
        app.reduce(support);
        assert(app.fold(support.server, "[") == "[");
        assert(!app.channel(support.server, "#room"));
        assert(!app.model.networks[support.server].clientTagDeny.empty());
        auto &supported = app.buffer(support.server, "#room");
        supported.nicks.push_back({"Other", "", "", false, 0});
        support.tags = {{"kind", "isupport"}};
        app.reduce(support);
        assert(app.fold(support.server, "[") == "{");
        assert(app.channel(support.server, "#room"));
        assert(app.model.networks[support.server].clientTagDeny.empty());
        Event mode;
        mode.type = "network";
        mode.server = support.server;
        mode.tags = {{"kind", "mode"}, {"command", "MODE"}};
        mode.params = {"#room", "+o", "Other"};
        app.reduce(mode);
        assert(supported.nicks.front().prefix == "@");
        support.tags["CHANTYPES"] = "";
        app.reduce(support);
        assert(!app.channel(support.server, "#room"));

        // Backloaded rows within one second precede the loaded newer fraction.
        auto &preciseRoom = app.buffer("fraction", "#room");
        Event fraction = old;
        fraction.server = preciseRoom.server;
        fraction.target = preciseRoom.target;
        fraction.id = "newer-fraction";
        fraction.time = "2026-11-05T00:00:00.900Z";
        fraction.timestamp = 1793836800;
        fraction.history = false;
        app.reduce(fraction);
        fraction.id = "older-fraction";
        fraction.time = "2026-11-05T01:00:00.100+01:00";
        fraction.history = true;
        app.reduce(fraction);
        assert(preciseRoom.messages.front().id == "older-fraction" &&
               preciseRoom.messages.back().id == "newer-fraction");
        app.markRead(preciseRoom);
        assert(preciseRoom.readMarker == "2026-11-05T00:00:00.900Z");

        Event caseNick;
        caseNick.type = "nick";
        caseNick.server = "test";
        caseNick.nick = "Other";
        caseNick.text = "OTHER";
        room.nicks.push_back({"Other", "account", "@", true, 1});
        app.activity_[room.id + "\nother"].push_back(100);
        app.reduce(caseNick); // Case-only nick changes must not self-insert/erase activity deques.
        assert(room.nicks.front().name == "OTHER" && room.nicks.front().away);
        assert(app.activity_.at(room.id + "\nother").size() == 1);
        Event pastJoin;
        pastJoin.type = "join";
        pastJoin.server = "test";
        pastJoin.target = "#past";
        pastJoin.nick = "Me";
        pastJoin.history = true;
        app.reduce(pastJoin);
        auto &past = app.buffer("test", "#past");
        assert(!past.joined && past.nicks.empty() && past.messages.empty());

        app.model.effects.clear();
        app.model.settings.workspace["visible_buffers"] = "elsewhere";
        Event mention = old;
        mention.history = false;
        mention.id = "mention-1";
        mention.text = "hi, mE!";
        app.reduce(mention);
        assert(std::count_if(app.model.effects.begin(), app.model.effects.end(),
                             [](const auto &e) { return e.type == "notify"; }) == 1);
        assert(std::none_of(app.model.effects.begin(), app.model.effects.end(),
                            [](const auto &e) { return e.type == "mention"; }));
        app.model.effects.clear();
        app.model.settings.foolRules.push_back({"OTHER"});
        mention.id = "mention-2";
        app.reduce(mention);
        assert(app.model.effects.empty());

        app.model.settings.presence = PresenceMode::Hidden;
        Event join;
        join.type = "join";
        join.server = "test";
        join.target = room.target;
        join.nick = "Quiet";
        const auto beforeHidden = room.messages.size();
        app.reduce(join);
        assert(room.messages.size() == beforeHidden);
        app.model.settings.presence = PresenceMode::Smart;
        join.nick = "Newcomer";
        join.id = "newcomer-join";
        join.time = "2026-02-02T02:40:00Z";
        join.timestamp = 1770000000;
        app.reduce(join);
        assert(room.messages.size() == beforeHidden + 1);
        const auto &joined = room.messages.back();
        assert(joined.id == join.id && joined.nick == join.nick && joined.time == join.time &&
               joined.timestamp == join.timestamp && joined.presence &&
               joined.activity == ActivityKind::Join && !joined.own);
        Event speaking = mention;
        speaking.nick = "Newcomer";
        speaking.id = "newcomer-message";
        speaking.text = "hello";
        app.reduce(speaking);
        assert(room.messages.size() == beforeHidden + 2 &&
               room.messages[room.messages.size() - 2].id == join.id &&
               !room.messages.back().presence &&
               room.messages.back().activity == ActivityKind::None);

        const string unloaded = "old-unloaded";
        Message saved;
        saved.id = unloaded;
        saved.nick = "Newcomer";
        saved.text = "durable old message";
        app.storage_.append(room.id, saved);
        Event removal;
        removal.type = "redact";
        removal.server = "test";
        removal.target = room.target;
        removal.id = unloaded;
        app.reduce(removal);
        assert(app.storage_.message(room.id, unloaded)->deleted);

        const auto authoritative = app.messageCount_;
        app.action({"search", room.id, "hello", {}});
        assert(app.messageCount_ == authoritative);
        assert(!app.buffer("test", "*search*", "search").messages.empty());

        Event rejected = send;
        rejected.text = "not delivered";
        rejected.label = "rejected-label";
        app.reduce(rejected);
        room.draft = "new text typed while waiting";
        Event failure;
        failure.type = "error";
        failure.server = "test";
        failure.target = room.target;
        failure.label = rejected.label;
        failure.text = "Cannot send to channel";
        failure.tags["send-failed"] = "1";
        failure.tags["original-text"] = rejected.text;
        app.reduce(failure);
        assert(room.draft == rejected.text + "\nnew text typed while waiting");
        assert(std::none_of(room.messages.begin(), room.messages.end(),
                            [&](const auto &m) { return m.label == rejected.label; }));
        auto afterFailure = app.storage_.history(room.id, 200);
        assert(std::none_of(afterFailure.begin(), afterFailure.end(),
                            [&](const auto &m) { return m.label == rejected.label; }));

        // A real absent-client send rejection restores submission ahead of the current draft.
        room.draft = "newer offline draft";
        app.action({"send", room.id, "offline submission 猫✨", {}});
        assert(room.draft == "offline submission 猫✨\nnewer offline draft");
        const auto rejectedDraft = room.draft;
        app.action({"send", room.id, {}, {}});
        assert(room.draft == rejectedDraft);
        room.draft = "same submitted and newer text";
        app.action({"send", room.id, room.draft, {}});
        assert(room.draft == "same submitted and newer text\nsame submitted and newer text");
        room.draft.clear();
        app.command(room, "/me disconnected action 猫");
        assert(room.draft == "/me disconnected action 猫");
        app.command(room, "/msg OfflinePeer disconnected private text ✨");
        assert(app.buffer("test", "OfflinePeer").draft == "disconnected private text ✨");
        const auto messageCount = room.messages.size();
        const auto preferenceDraft = room.draft, currentReadMarker = room.readMarker;
        assert(app.model.settings.messageLayouts.empty());
        app.command(room, "/messagestyle irc");
        assert(app.model.settings.messageLayouts.at(room.id) == MessageLayout::Irc);
        Model preferenceReload;
        app.storage_.load(preferenceReload);
        assert(preferenceReload.settings.messageLayouts == app.model.settings.messageLayouts);
        app.command(room, "/messagestyle bubbles");
        assert(app.model.settings.messageLayouts.at(room.id) == MessageLayout::Bubbles);
        app.command(room, "/messagestyle");
        assert(app.model.settings.messageLayouts.at(room.id) == MessageLayout::Irc);
        app.command(room, "/messagestyle");
        assert(app.model.settings.messageLayouts.at(room.id) == MessageLayout::Bubbles);
        app.command(room, "/messagestyle stacked");
        assert(app.model.settings.messageLayouts.at(room.id) == MessageLayout::Stacked);
        app.storage_.load(preferenceReload);
        assert(preferenceReload.settings.messageLayouts == app.model.settings.messageLayouts);
        app.command(room, "/messagestyle default");
        assert(app.model.settings.messageLayouts.empty());
        app.command(room, "/messagestyle stacked");
        app.command(room, "/messagestyle invalid");
        assert(app.model.settings.messageLayouts.at(room.id) == MessageLayout::Stacked);
        assert(room.messages.size() == messageCount + 1 && room.messages.back().presence &&
               room.messages.back().text == app.model.status && room.draft == preferenceDraft &&
               room.readMarker == currentReadMarker);

        auto &dm = app.buffer("test", "Alice", "query");
        dm.draft = "unfinished DM";
        Message personal;
        personal.id = "personal-message";
        personal.nick = "Alice";
        personal.text = "private history";
        app.insert(dm, personal);
        const auto oldDm = dm.id;
        app.model.activeBuffer = oldDm;
        app.model.settings.workspace["0"] = oldDm;
        Event renamed;
        renamed.type = "nick";
        renamed.server = "test";
        renamed.nick = "Alice";
        renamed.text = "Bob";
        app.reduce(renamed);
        assert(!app.model.buffers.contains(oldDm));
        auto &bob = app.buffer("test", "Bob");
        assert(bob.draft == "unfinished DM" && app.model.activeBuffer == bob.id);
        assert(app.model.settings.workspace["0"] == bob.id);
        assert(app.storage_.message(bob.id, personal.id));
        const auto bobMessages = bob.messages.size();
        Event replacement = old;
        replacement.history = false;
        replacement.target = "Me";
        replacement.nick = "Alice";
        replacement.id = "new-alice";
        replacement.text = "new person";
        app.reduce(replacement);
        assert(app.buffer("test", "Alice").messages.back().id == "new-alice");
        assert(bob.messages.size() == bobMessages);
        // Negotiated RENAME changes the identity, not the title to its reason.
        ServerConfig renamedServer;
        renamedServer.name = "rename";
        renamedServer.channels = {"#Old", "#New"};
        app.model.servers.push_back(renamedServer);
        auto &source = app.buffer(renamedServer.name, "#Old");
        auto &destination = app.buffer(renamedServer.name, "#New");
        source.joined = true;
        source.topic = "current live topic";
        source.nicks.push_back({"LiveMember", "account", "@", true, 10});
        source.typing["LiveMember"] = app.model.now;
        source.draft = "source draft";
        destination.draft = "destination draft";
        destination.topic = "stale topic";
        destination.nicks.push_back({"StaleMember", "", "", false, 0});
        Message channelHistory = personal;
        channelHistory.id = "source-history";
        app.insert(source, channelHistory);
        channelHistory.id = "destination-history";
        app.insert(destination, channelHistory);
        const string sourceId = source.id, destinationId = destination.id;
        app.model.activeBuffer = sourceId;
        app.model.settings.workspace["41"] = sourceId;
        app.model.settings.workspace["42"] = sourceId;
        app.model.settings.workspace["visible_buffers"] = sourceId;
        app.model.settings.workspace["last_buffer:rename"] = sourceId;
        app.model.settings.workspace["settings_feedback"] = sourceId;
        app.model.settings.messageLayouts[sourceId] = MessageLayout::Stacked;
        app.model.settings.messageLayouts[destinationId] = MessageLayout::Irc;
        app.model.settings.channelPresence[sourceId] = PresenceMode::All;
        app.model.actions.push_back({"history", sourceId, {}, {}});
        app.activeHistory_["rename-history"] = sourceId;
        app.requestedHistory_.insert(sourceId);
        app.storage_.queueSend(source, "rename-submission", "recoverable text");
        app.queuedSends_["rename-submission"] = {sourceId, "recoverable text", 1};
        Event channelPending = send;
        channelPending.server = renamedServer.name;
        channelPending.target = source.target;
        channelPending.label = "rename-submission";
        channelPending.tags["submission"] = channelPending.label;
        app.reduce(channelPending);
        bool identityDelivered = false;
        app.model.bufferRenamed = [&](const string &from, const string &to) {
            identityDelivered = true;
            assert(from == sourceId && to == destinationId);
            assert(!app.model.buffers.contains(from));
            const auto &migrated = app.model.buffers.at(to);
            assert(migrated.draft == "source draft\ndestination draft");
            assert(migrated.joined && migrated.topic == "current live topic");
            assert(migrated.nicks.size() == 1 && migrated.nicks.front().name == "LiveMember");
            assert(app.model.settings.workspace.at("41") == to &&
                   app.model.settings.workspace.at("42") == to);
            assert(app.activeHistory_.at("rename-history") == to);
            assert(app.queuedSends_.at("rename-submission").buffer == to);
            assert(app.model.servers.back().channels == vector<string>{"#New"});
            assert(app.storage_.message(to, "source-history") &&
                   app.storage_.message(to, "destination-history"));
        };
        Event channelRename;
        channelRename.type = "network";
        channelRename.server = renamedServer.name;
        channelRename.nick = "Operator";
        channelRename.target = "#Old";
        channelRename.params = {"#Old", "#New", ""};
        channelRename.tags = {{"kind", "rename"}, {"command", "RENAME"}};
        app.reduce(channelRename);
        assert(identityDelivered);
        auto &newRoom = app.model.buffers.at(destinationId);
        assert(newRoom.title == "#New" && newRoom.typing.contains("LiveMember"));
        assert(app.model.actions.back().buffer == destinationId &&
               app.requestedHistory_.contains(destinationId));
        assert(app.model.settings.channelPresence.at(destinationId) == PresenceMode::All);
        assert(app.model.settings.messageLayouts.at(destinationId) == MessageLayout::Stacked &&
               !app.model.settings.messageLayouts.contains(sourceId) &&
               app.model.settings.messageLayouts.at(room.id) == MessageLayout::Stacked);
        assert(app.model.settings.workspace.at("last_buffer:rename") == destinationId &&
               app.model.settings.workspace.at("settings_feedback") == sourceId);
        assert(app.model.settings.workspace.at("visible_buffers") == destinationId);
        assert(app.save());
        app.storage_.load(preferenceReload);
        assert(preferenceReload.settings.messageLayouts == app.model.settings.messageLayouts);
        assert(std::all_of(app.pending_.begin(), app.pending_.end(), [&](const auto &entry) {
            return entry.second.label != "rename-submission" ||
                   entry.second.buffer == destinationId;
        }));
        app.model.bufferRenamed = [&](const string &from, const string &to) {
            assert(from == destinationId && to == destinationId);
            assert(app.model.buffers.at(to).target == "#NEW");
        };
        channelRename.target = "#New";
        channelRename.params = {"#New", "#NEW", "Case change"};
        channelRename.text = "Case change";
        app.reduce(channelRename);
        assert(newRoom.draft == "source draft\ndestination draft" && newRoom.title == "#NEW" &&
               newRoom.joined);
        app.model.bufferRenamed = {};
        channelRename.history = true;
        channelRename.params = {"#NEW", "#Past", "Past rename"};
        channelRename.text = "Past rename";
        app.reduce(channelRename);
        assert(newRoom.target == "#NEW" && !app.model.buffers.contains("rename/#past"));

        // Closing after pending-history handoff must not require a live queued backup.
        auto &closing = app.buffer("test", "ClosePeer", "query");
        const string closingId = closing.id, closingTarget = closing.target;
        app.command(closing, "/messagestyle irc");
        Message unfinished;
        unfinished.id = app.localId();
        unfinished.label = "handed-off-close";
        unfinished.text = "unconfirmed submission";
        unfinished.own = unfinished.pending = true;
        app.insert(closing, unfinished);
        Message confirmed;
        confirmed.id = "confirmed-close-history";
        confirmed.text = "preserved confirmed history";
        confirmed.own = true;
        app.insert(closing, confirmed, true, {}, true);
        app.action({"close_buffer", closingId, {}, {}});
        assert(!app.model.buffers.contains(closingId));
        assert(!app.storage_.message(closingId, unfinished.id));
        assert(app.storage_.message(closingId, confirmed.id));
        Event lateFailure = failure;
        lateFailure.target = closingTarget;
        lateFailure.label = unfinished.label + ".part1";
        lateFailure.tags["original-text"] = "late unseen fragment";
        app.reduce(lateFailure);
        assert(!app.model.buffers.contains(closingId));
        assert(app.model.settings.messageLayouts.at(closingId) == MessageLayout::Irc);
        assert(app.save());
        app.storage_.load(preferenceReload);
        assert(preferenceReload.settings.messageLayouts.at(closingId) == MessageLayout::Irc &&
               !preferenceReload.buffers.contains(closingId));
        auto &reopened = app.buffer("test", closingTarget, "query");
        assert(reopened.id == closingId &&
               app.model.settings.messageLayouts.at(reopened.id) == MessageLayout::Irc);
        app.command(reopened, "/messagestyle default");
        app.storage_.load(preferenceReload);
        assert(!preferenceReload.settings.messageLayouts.contains(closingId) &&
               preferenceReload.settings.messageLayouts.at(destinationId) ==
                   MessageLayout::Stacked);

        // A failed preference commit must not authorize deleting an imported layout.
        assert(app.save());
        const auto preferences =
            std::filesystem::path(std::getenv("XDG_CONFIG_HOME")) / "blastirc" / "settings.toml";
        const auto backup = preferences.string() + ".saved";
        std::filesystem::rename(preferences, backup);
        std::filesystem::create_directory(preferences);
        assert(!app.save());
        assert(std::filesystem::is_directory(preferences));
        // Save and Connect must not tear down a connection after a failed commit.
        const auto saveError = app.model.status;
        auto &connectionConfig = app.model.servers.back();
        connectionConfig.host = "127.0.0.1";
        connectionConfig.port = 1;
        connectionConfig.tls = false;
        if (app.model.identities.empty())
            app.model.identities.push_back(Identity{});
        connectionConfig.identity = app.model.identities.front().name;
        const string connectionName = connectionConfig.name;
        app.clients_[connectionName] =
            std::make_unique<NetworkClient>(connectionConfig, app.model.identities.front());
        auto *const unchangedClient = app.client(connectionName);
        unchangedClient->send(newRoom.target, "queued before failed Save and Connect", {},
                              "save-connect-preserved");
        auto &unchangedNetwork = app.model.networks[connectionName];
        unchangedNetwork.state = "Ready";
        unchangedNetwork.error = "existing upstream status";
        const auto currentCaps = unchangedNetwork.caps;
        const auto currentDraft = newRoom.draft;
        app.model.status = "before Save and Connect";
        const auto failedRequest = ++app.model.settingsSaveRequest;
        app.action({"save-connect", newRoom.id, connectionName, {}, failedRequest});
        assert(app.client(connectionName) == unchangedClient);
        assert(unchangedNetwork.state == "Ready" &&
               unchangedNetwork.error == "existing upstream status" &&
               unchangedNetwork.caps == currentCaps);
        assert(newRoom.joined && newRoom.draft == currentDraft);
        assert(app.model.status == saveError);
        assert(app.model.settingsSaveResult.requestId == failedRequest &&
               !app.model.settingsSaveResult.success &&
               app.model.settingsSaveResult.error == saveError);
        app.clients_.erase(connectionName); // Never started; no transport was contacted.
        std::filesystem::remove(preferences);
        std::filesystem::rename(backup, preferences);
        // Only a matching manual success may retire its previously owned error.
        const auto repairedRequest = ++app.model.settingsSaveRequest;
        app.action({"save", {}, {}, {}, failedRequest}); // Obsolete success cannot clear it.
        app.action({"save", {}, {}, {}});                // Neither can unrelated id-zero actions.
        assert(app.save()); // Direct persistence cannot publish or retire a manual result.
        app.model.actions.clear();
        app.lastSave_ = 0;
        app.tick(app.model.now + 31); // Exercise actual automatic persistence.
        assert(app.model.settingsSaveResult.requestId == failedRequest &&
               !app.model.settingsSaveResult.success &&
               app.model.settingsSaveResult.error == saveError && app.model.status == saveError);
        app.action({"save", {}, {}, {}, repairedRequest});
        assert(app.model.settingsSaveResult.requestId == repairedRequest &&
               app.model.settingsSaveResult.success && app.model.settingsSaveResult.error.empty());
        assert(app.model.status.empty());

        // A repaired save must not erase newer feedback from another producer.
        std::filesystem::rename(preferences, backup);
        std::filesystem::create_directory(preferences);
        const auto secondFailure = ++app.model.settingsSaveRequest;
        app.action({"save", {}, {}, {}, secondFailure});
        assert(app.model.settingsSaveResult.requestId == secondFailure &&
               !app.model.settingsSaveResult.success &&
               !app.model.settingsSaveResult.error.empty());
        std::filesystem::remove(preferences);
        std::filesystem::rename(backup, preferences);
        Event newerFeedback;
        newerFeedback.type = "error";
        newerFeedback.server = connectionName;
        newerFeedback.text = "A newer transport error";
        app.reduce(newerFeedback);
        assert(app.model.status == newerFeedback.text);
        const auto latestSuccess = ++app.model.settingsSaveRequest;
        app.action({"save", {}, {}, {}, latestSuccess});
        assert(app.model.settingsSaveResult.requestId == latestSuccess &&
               app.model.settingsSaveResult.success && app.model.settingsSaveResult.error.empty());
        assert(app.model.status == newerFeedback.text);

        // Live invalid profile edits cannot escape through direct save or autosave.
        app.model.firstRun = false;
        assert(app.save());
        const auto profilePath = preferences.parent_path() / "config.toml";
        auto profileBytes = [&] {
            std::ifstream input(profilePath);
            return string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
        };
        const auto validProfiles = profileBytes();
        const auto validNick = app.model.identities.front().nick;
        app.model.identities.front().nick = "#bad";
        const auto invalidRequest = ++app.model.settingsSaveRequest;
        app.action({"save", {}, {}, {}, invalidRequest});
        assert(app.model.settingsSaveResult.requestId == invalidRequest &&
               !app.model.settingsSaveResult.success &&
               !app.model.settingsSaveResult.error.empty());
        const auto invalidError = app.model.settingsSaveResult.error;
        assert(profileBytes() == validProfiles);
        assert(!app.save() && profileBytes() == validProfiles);
        app.tick(app.model.now + 31);
        assert(profileBytes() == validProfiles &&
               app.model.settingsSaveResult.requestId == invalidRequest &&
               app.model.settingsSaveResult.error == invalidError);
        app.model.identities.front().nick = validNick;
        assert(app.save());

        // Shutdown's final core tick must materialize accepted commands before persistence.
        auto &utility = app.buffer(app.model.servers.front().name, "*server*", "server");
        app.model.activeBuffer = utility.id;
        const string shutdownQuery =
            utility.server + "/" + app.fold(utility.server, "ShutdownPeer");
        app.model.actions.push_back({"command", utility.id, "/query ShutdownPeer", {}});
        app.tick(app.model.now + .1);
        assert(app.model.actions.empty() && app.model.activeBuffer == shutdownQuery);
        assert(app.model.buffers.at(shutdownQuery).kind == "query");
        assert(app.save());
        Model shutdownReload;
        app.storage_.load(shutdownReload);
        assert(shutdownReload.activeBuffer == shutdownQuery);
        assert(shutdownReload.buffers.at(shutdownQuery).target == "ShutdownPeer");
    }
};
} // namespace blast
int main() {
    const auto path = std::filesystem::temp_directory_path() /
                      ("blastirc-reducer-check-" + std::to_string(getpid()) + "-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(path);
    const char *config = std::getenv("XDG_CONFIG_HOME");
    const char *data = std::getenv("XDG_DATA_HOME");
    const std::string savedConfig = config ? config : "", savedData = data ? data : "";
    const bool hadConfig = config, hadData = data;
    setenv("XDG_CONFIG_HOME", path.c_str(), 1);
    setenv("XDG_DATA_HOME", path.c_str(), 1);
    if (std::getenv("BLAST_TEST_INSERT_TEXT"))
        blast::ApplicationRegression::recentInsertTextActions();
    else if (std::getenv("BLAST_TEST_DCC"))
        blast::ApplicationRegression::directTransferLifecycle();
    else if (std::getenv("BLAST_TEST_SIDEBAR"))
        blast::ApplicationRegression::sidebarPreferences();
    else if (std::getenv("BLAST_TEST_ATTENTION")) {
        blast::ApplicationRegression::notificationPolicies();
        blast::ApplicationRegression::foolPolicy();
    } else if (std::getenv("BLAST_TEST_DESKTOP")) {
        blast::ApplicationRegression::globalRead();
        blast::ApplicationRegression::desktopLinkAndAway();
    } else if (std::getenv("BLAST_TEST_PRESENCE"))
        blast::ApplicationRegression::userProfiles();
    else if (std::getenv("BLAST_TEST_SEARCH"))
        blast::ApplicationRegression::privateSojuSearch();
    else if (std::getenv("BLAST_TEST_COMPOSER_WIRE")) {
        blast::ApplicationRegression::sendBeforeJoin();
        blast::ApplicationRegression::sendOnDiscoveredSojuChild();
        blast::ApplicationRegression::outboxCapacityKeepsFailedRows();
        blast::ApplicationRegression::activeHistoryKeepsOutgoingTail();
        blast::ApplicationRegression::sendDuringOtherChannelHistory();
        blast::ApplicationRegression::appOriginAfterSwitch();
    } else if (std::getenv("BLAST_TEST_CHANNELS")) {
        blast::ApplicationRegression::appOriginAfterSwitch();
        blast::ApplicationRegression::unlabeledChannelToolsLifecycle("reopen-before-324");
        blast::ApplicationRegression::unlabeledChannelToolsLifecycle("closed-324-before-329");
        blast::ApplicationRegression::unlabeledChannelToolsLifecycle("closed-mid-ban-with-mode-reopen");
    } else if (std::getenv("BLAST_TEST_HISTORY_ANCHOR")) {
        blast::ApplicationRegression::retainedHistoryCursors();
        blast::ApplicationRegression::unknownTimeAroundPreservesNativeOrder();
    } else if (std::getenv("BLAST_TEST_HISTORY_ECHO")) {
        blast::ApplicationRegression::startupHistoryEcho();
        blast::ApplicationRegression::previewCatchupProvenance();
        blast::ApplicationRegression::idlessReplayReusesUnloadedServerRow();
        blast::ApplicationRegression::sendStatuses();
    } else if (std::getenv("BLAST_TEST_COLLECTIONS"))
        blast::ApplicationRegression::collections();
    else {
        blast::ApplicationRegression::recentInsertTextActions();
        blast::ApplicationRegression::collections();
        blast::ApplicationRegression::run();
        blast::ApplicationRegression::directTransferLifecycle();
    }
    if (hadConfig)
        setenv("XDG_CONFIG_HOME", savedConfig.c_str(), 1);
    else
        unsetenv("XDG_CONFIG_HOME");
    if (hadData)
        setenv("XDG_DATA_HOME", savedData.c_str(), 1);
    else
        unsetenv("XDG_DATA_HOME");
    std::filesystem::remove_all(path);
    std::cout << "application reducer checks passed\n";
}
