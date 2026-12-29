#include "application.hpp"
#include "application_detail.hpp"
#include "commands.hpp"
#include "irc/protocol.hpp"
#include "irc/sts.hpp"
#include "typed_formatting.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <iostream>
#include <limits>
#include <openssl/sha.h>
#include <optional>
#include <ranges>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <unistd.h>
#include <utility>

namespace blast {
using namespace application_detail;
namespace {
constexpr char activityStatusPrefix[] = "New message in ";
constexpr auto idleAwayReason = "Idle on desktop";

void checkLinkedCertificate(const Model &model, const ServerConfig &selected) {
    const auto host = irc::linkHostKey(selected.host);
    const auto sts = irc::loadSts(selected.host);
    if (!selected.tls && !sts)
        return;
    const int port = sts ? sts->port : selected.port;
    if (selected.tls && selected.port == port && selected.trustedCertificate &&
        selected.trustedCertificate->matches(selected.host, port))
        return;
    for (const auto &profile : model.servers)
        if (profile.tls && profile.port == port && profile.trustedCertificate &&
            irc::linkHostKey(profile.host) == host &&
            profile.trustedCertificate->matches(profile.host, port))
            throw std::runtime_error(
                "This endpoint has a saved certificate. Open its existing network instead.");
}

int64_t epoch() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
bool whoisNumeric(const string &command) {
    return command == "276" || command == "301" || command == "307" || command == "310" ||
           command == "311" || command == "312" || command == "313" || command == "317" ||
           command == "318" || command == "319" || command == "320" || command == "330" ||
           command == "335" || command == "338" || command == "378" || command == "379" ||
           command == "671";
}
size_t channelListIndex(char key) {
    return static_cast<size_t>(std::ranges::find(channelListKinds, key, &ChannelListKind::key) -
                               channelListKinds.begin());
}
string commandQueryError(const Event &e, const string &code, const char *fallback) {
    if (const auto error = tag(e, "error"); !error.empty())
        return error.substr(0, 4096);
    if (e.type == "error" || code == "FAIL" || code == "263" ||
        (code.size() == 3 && (code.front() == '4' || code.front() == '5'))) {
        const auto &text = e.params.empty() ? e.text : e.params.back();
        return text.empty() ? fallback : text.substr(0, 4096);
    }
    return {};
}
bool channelMaskToken(std::string_view mask) {
    return !mask.empty() && mask.size() <= 512 && mask.front() != ':' &&
           std::ranges::none_of(mask, [](unsigned char c) {
               return c <= ' ' || c == ',' || c == 127;
           });
}
string lower(string value) {
    for (char &c : value)
        if (c >= 'A' && c <= 'Z')
            c += 32;
    return value;
}
std::pair<string, string> word(const string &text) {
    const auto first = text.find_first_not_of(" \t");
    if (first == string::npos)
        return {};
    auto end = text.find_first_of(" \t", first);
    if (end == string::npos)
        return {text.substr(first), {}};
    auto rest = text.find_first_not_of(" \t", end);
    return {text.substr(first, end - first), rest == string::npos ? string{} : text.substr(rest)};
}
vector<string> commaWords(const string &value) {
    vector<string> result;
    size_t start = 0;
    while (start < value.size()) {
        auto end = value.find(',', start);
        if (end == string::npos)
            end = value.size();
        if (end > start)
            result.push_back(value.substr(start, end - start));
        start = end + 1;
    }
    return result;
}
bool chronologyKnown(const Message &message) {
    return ((message.history || message.timestampFromHistory) && message.timestamp > 0) ||
           irc::parseTimestampParts(message.time).has_value();
}
bool chronologyLess(const Message &a, const Message &b) {
    if (orderingTime(a) != orderingTime(b))
        return orderingTime(a) < orderingTime(b);
    return markerFraction(a.time) < markerFraction(b.time);
}
bool historyMessageLess(const Message &a, const Message &b) {
    if (orderingTime(a) != orderingTime(b))
        return orderingTime(a) < orderingTime(b);
    const auto aFraction = markerFraction(a.time), bFraction = markerFraction(b.time);
    if (aFraction != bFraction)
        return aFraction < bFraction;
    return historyTieLess(a, b);
}
using ReadPosition = std::pair<Storage::ReadPosition, size_t>;
constexpr auto lastReadOrder = std::numeric_limits<int64_t>::max();
constexpr auto lastReadIndex = std::numeric_limits<size_t>::max();
ReadPosition timestampReadPosition(irc::Timestamp time) {
    return {{time.seconds, time.nanoseconds, lastReadOrder, lastReadOrder}, lastReadIndex};
}
ReadPosition readRowPosition(const Message &row, size_t index) {
    return {messageReadKey(row), index};
}
string eventBody(const Event &e) {
    if (tag(e, "command") == "324" &&
        (e.params.size() < 3 || e.params[2].find('k') != string::npos)) {
        if (e.params.size() < 3)
            return "324 (parameters redacted)";
        return "324 " + e.params[1] + " " + e.params[2] +
               (e.params.size() > 3 ? " (parameters redacted)" : "");
    }
    if (!e.text.empty())
        return e.text;
    string out = tag(e, "command");
    for (const auto &p : e.params) {
        if (!out.empty())
            out += ' ';
        out += p;
    }
    return out;
}
bool unsafeLine(const string &text) {
    return text.find_first_of("\r\n") != string::npos || text.find('\0') != string::npos;
}
bool submissionPart(std::string_view label, std::string_view submission) {
    if (label == submission)
        return true;
    if (!label.starts_with(submission))
        return false;
    label.remove_prefix(submission.size());
    return label.starts_with(".part") && label.size() > 5 &&
           std::all_of(label.begin() + 5, label.end(),
                       [](unsigned char c) { return std::isdigit(c); });
}
std::string_view submissionRoot(std::string_view label) {
    const auto part = label.rfind(".part");
    return part != std::string_view::npos && submissionPart(label, label.substr(0, part))
               ? label.substr(0, part)
               : label;
}
bool localOutboxDraft(const Message &row) {
    return row.sendStatus == SendStatus::Waiting || row.sendStatus == SendStatus::Failed;
}
void resolveSojuEndpoint(ServerConfig &child, const ServerConfig &parent) {
    child.host = parent.host;
    child.port = parent.port;
    child.tls = parent.tls;
    child.trustedCertificate = parent.trustedCertificate;
    child.proxy = parent.proxy;
    child.identity = parent.identity;
    child.sasl = parent.sasl;
    child.password.clear();
    child.passwordRef.clear();
    child.bouncer = "soju:" + child.sojuNetworkId;
    child.sojuTrustedFileHost = parent.sojuTrustedFileHost;
}
struct EffectiveConnection {
    const ServerConfig *parent = nullptr;
    const Identity *identity = nullptr;
    std::optional<ServerConfig> child;
};
EffectiveConnection effectiveConnection(const Model &model, const ServerConfig &profile) {
    EffectiveConnection result;
    if (!profile.sojuParent.empty()) {
        const auto parent = std::ranges::find_if(model.servers, [&](const auto &server) {
            return server.name == profile.sojuParent && server.sojuAccount;
        });
        if (parent == model.servers.end())
            return result;
        result.parent = &*parent;
        result.child = profile;
        resolveSojuEndpoint(*result.child, *parent);
    }
    const auto &effective = result.child ? *result.child : profile;
    const auto identity = std::ranges::find(model.identities, effective.identity, &Identity::name);
    if (identity != model.identities.end())
        result.identity = &*identity;
    return result;
}
} // namespace

string sojuSessionKey(const ServerConfig &config, const Identity &identity) {
    string serialized;
    auto field = [&](const string &value) {
        serialized += std::to_string(value.size()) + ":" + value;
    };
    for (const auto *value :
         {&config.name, &config.host, &config.identity, &config.sasl,
          config.passwordRef.empty() ? &config.password : &config.passwordRef, &config.bouncer,
          &config.sojuParent, &config.sojuNetworkId, &config.sojuTrustedFileHost,
          &identity.username, identity.passwordRef.empty() ? &identity.password : &identity.passwordRef,
          &identity.nick, &identity.realname, &identity.certificate, &identity.key})
        field(*value);
    field(std::to_string(config.port));
    field(config.tls ? "tls" : "plain");
    if (config.trustedCertificate) {
        const auto &certificate = *config.trustedCertificate;
        field(certificate.host);
        field(std::to_string(certificate.port));
        field(certificate.sha256);
    }
    if (const auto &proxy = config.proxy) {
        field("proxy");
        field(proxy->type == irc::ProxyType::HttpConnect ? "http-connect" : "socks5");
        field(proxy->host);
        field(std::to_string(proxy->port));
        field(proxy->username);
        field(proxy->password);
    }
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char *>(serialized.data()), serialized.size(), digest);
    return string(reinterpret_cast<const char *>(digest), sizeof(digest));
}
namespace {
string outboxProfileKey(const Model &model, const string &server) {
    const auto profile = std::ranges::find(model.servers, server, &ServerConfig::name);
    if (profile == model.servers.end() || (!profile->sojuParent.empty() && !profile->sojuEnabled))
        return {};
    const auto effective = effectiveConnection(model, *profile);
    return effective.identity
               ? sojuSessionKey(effective.child ? *effective.child : *profile, *effective.identity)
               : string{};
}
} // namespace
std::optional<SojuFileHostContext> sojuFileHostContext(const Model &model, const string &source) {
    if (usesNetworkProxy(model, source))
        return {};
    auto child = std::find_if(model.servers.begin(), model.servers.end(),
                              [&](const auto &s) { return s.name == source; });
    if (child == model.servers.end() || child->sojuParent.empty() || !child->sojuEnabled)
        return {};
    auto parent = std::find_if(model.servers.begin(), model.servers.end(), [&](const auto &s) {
        return s.name == child->sojuParent && s.sojuAccount;
    });
    auto live = model.networks.find(source);
    auto control = model.networks.find(child->sojuParent);
    if (parent == model.servers.end() || parent->sasl != "PLAIN" ||
        live == model.networks.end() ||
        control == model.networks.end() || live->second.state != "Ready" ||
        control->second.state != "Ready" || !live->second.saslAuthenticated ||
        !control->second.saslAuthenticated || live->second.fileHost.empty())
        return {};
    auto identity = std::find_if(model.identities.begin(), model.identities.end(),
                                 [&](const auto &i) { return i.name == parent->identity; });
    if (identity == model.identities.end() || identity->username.empty() ||
        (identity->password.empty() && identity->passwordRef.empty()) ||
        identity->username.find_first_of("/:\r\n") != string::npos || unsafeLine(identity->username))
        return {};
    ServerConfig resolved = *child;
    resolveSojuEndpoint(resolved, *parent);
    if (control->second.sojuSessionKey != sojuSessionKey(*parent, *identity) ||
        live->second.sojuSessionKey != sojuSessionKey(resolved, *identity))
        return {};
    if (!trustedSojuUploadEndpoint(live->second.fileHost, parent->host,
                                   parent->sojuTrustedFileHost))
        return {};
    return SojuFileHostContext{source,
                               parent->name,
                               child->sojuNetworkId,
                               parent->host,
                               identity->username,
                               live->second.fileHost,
                               parent->sojuTrustedFileHost,
                               identity->password,
                               live->second.sessionGeneration,
                               control->second.sessionGeneration,
                               identity->passwordRef};
}
bool sojuFileHostContextCurrent(const Model &model, const SojuFileHostContext &context) {
    const auto current = sojuFileHostContext(model, context.source);
    return current && *current == context;
}

Application::Application(bool exclusiveWriter, std::stop_token credentialStop,
                         std::function<void()> sendReady)
    : credentialStop_(credentialStop), sendReady_(std::move(sendReady)),
      storage_(exclusiveWriter, std::move(credentialStop)) {
    const auto serial = std::chrono::high_resolution_clock::now().time_since_epoch().count();
    idPrefix_ = "local:" + std::to_string(serial) + ":" + std::to_string(getpid()) + ":";
    try {
        storage_.load(model);
    } catch (const std::exception &e) {
        savingAllowed_ = false;
        report(string("Configuration was not loaded; original files will not be overwritten: ") +
               e.what());
    }
    if (model.firstRun) {
        model.servers.clear();
        model.identities.clear();
    }
    adoptSojuProfiles();
    if (!model.credentialMigrationError.empty())
        report(model.credentialMigrationError);
    rememberProfilePublication();
    for (const auto &s : model.servers) {
        auto &n = model.networks[s.name];
        n.name = s.name;
        for (const auto &identity : model.identities)
            if (identity.name == s.identity) {
                n.nick = identity.nick;
                break;
            }
        buffer(s.name, "*server*", "server");
        for (const auto &target : s.channels)
            buffer(s.name, target);
    }
    for (auto &[id, b] : model.buffers) {
        b.id = id;
        reviseMessages(b);
        if (b.kind == "summary")
            continue;
        b.joined = false;
        b.loading = false;
        b.initialHistorySync = HistorySyncState::Idle;
        b.typing.clear();
        b.nicks.clear();
        for (auto &m : b.messages)
            m.history = true;
        // Only the five most recent timestamps per nick are needed for SMART.
        try {
            storage_.visitRecentSpeakers(
                id, std::clamp(model.settings.maxMessages, 1, 100000),
                [this, &b](std::string_view nick, int64_t timestamp) { activity(b, nick, timestamp); });
        } catch (const std::exception &e) {
            report(e.what(), b.server);
        }
        recount(b);
    }
    messageCount_ = 0;
    typingEnabled_ = model.settings.typingSend;
    for (const auto &[id, b] : model.buffers)
        if (b.kind != "search" && b.kind != "summary")
            messageCount_ += b.messages.size();
    set<string> interrupted;
    for (const auto &[id, b] : model.buffers)
        if (std::any_of(b.messages.begin(), b.messages.end(),
                        [](const auto &m) { return m.own && m.pending; }))
            interrupted.insert(b.server);
    for (const auto &server : interrupted) {
        Event failed;
        failed.server = server;
        failed.tags["unconfirmed"] = "1";
        failSends(failed, "Previous session ended before confirmation");
    }
    trim();
    if (model.activeBuffer.empty() && !model.buffers.empty())
        model.activeBuffer = model.buffers.begin()->first;
    if (savingAllowed_ && !model.firstRun) {
        vector<string> initial;
        for (const auto &s : model.servers)
            if (s.sojuParent.empty() && s.sojuEnabled)
                initial.push_back(s.name);
        for (const auto &name : initial)
            connect(name);
    }
}
std::unique_ptr<Application> Application::restoreDesktopSession(std::stop_token credentialStop,
                                                                std::function<void()> sendReady) {
    auto app = std::make_unique<Application>(true, std::move(credentialStop), std::move(sendReady));
    app->refreshMentions();
    return app;
}
Application::~Application() noexcept {
    shuttingDown_ = true;
    for (auto &[id, task] : dccTasks_)
        if (task.worker) task.worker->cancel();
    dccTasks_.clear();
    model.dcc.transfers.clear();
    for (auto &[name, c] : clients_) {
        try {
            c->stop();
        } catch (...) {
        }
    }
    drainClients(EventClock::time_point::max());
    for (const auto &[server, c] : clients_) {
        Event failed;
        failed.server = server;
        failed.tags["unconfirmed"] = "1";
        failed.tags["queued-unconfirmed"] = "1";
        try {
            failSends(failed, "Application closed before the send reached pending history");
        } catch (const std::exception &error) {
            std::cerr << "BlastIRC: " << error.what() << '\n';
        }
    }
    try {
        save();
    } catch (...) {
    } // Destruction must not mask an earlier shutdown failure.
}
string Application::fold(const string &server, std::string_view value) const {
    auto mapping = caseMapping_.find(server);
    return mapping == caseMapping_.end() ? irc::casefold(value)
                                         : irc::casefold(value, mapping->second);
}
bool Application::channel(const string &server, const string &target) const {
    auto types = channelTypes_.find(server);
    return !target.empty() &&
           (types == channelTypes_.end() ? string("#&+!") : types->second).find(target[0]) !=
               string::npos;
}
bool Application::visible(const Buffer &b) const {
    const auto i = model.settings.workspace.find("visible_buffers");
    return (i == model.settings.workspace.end() ? model.activeBuffer : i->second) == b.id;
}
Buffer &Application::buffer(const string &server, const string &target, const string &kind,
                            bool quiet) {
    string id = server + "/" + fold(server, target);
    auto it = model.buffers.find(id);
    if (it != model.buffers.end() && fold(server, it->second.target) != fold(server, target))
        it = model.buffers.end();
    if (it == model.buffers.end()) {
        it = std::find_if(model.buffers.begin(), model.buffers.end(), [&](const auto &entry) {
            return entry.second.server == server &&
                   fold(server, entry.second.target) == fold(server, target);
        });
    }
    if (it == model.buffers.end()) {
        if (model.buffers.contains(id))
            throw std::runtime_error("Conflicting IRC buffer identifier: " + id);
        Buffer value;
        value.id = id;
        value.server = server;
        value.target = target;
        value.title = target;
        value.kind = kind.empty() ? (channel(server, target) ? "channel" : "query") : kind;
        value.archived = quiet && value.kind == "query";
        peersDirty_ |= value.kind == "query";
        if (savingAllowed_) {
            if (const auto stored = storage_.sourceBuffer(id)) {
                value.setConversationNotificationLevel(stored->conversationNotificationLevel());
                value.readMarker = stored->readMarker;
                value.archived |= stored->archived;
            }
            storage_.seedChatActivity(value);
            storage_.loadHistoryState(value);
        }
        reviseMessages(value);
        it = model.buffers.emplace(id, std::move(value)).first;
    }
    return it->second;
}
void Application::repairChatActivity(Buffer &b) {
    for (auto &[id, key] : b.replayChatKeys)
        if (savingAllowed_)
            if (auto stored = storage_.message(b.id, id)) {
                key.sequence = stored->storageSequence;
                b.chatReplaySequences.insert(key.sequence);
            }
    if (savingAllowed_)
        storage_.seedChatActivity(b, false);
    else {
        b.lastChatTimestamp = b.lastChatSequence = 0;
        b.lastChatTime.clear();
        b.lastChatId.clear();
    }
    for (auto &row : b.messages) {
        if (row.history || b.replayChatKeys.contains(row.id))
            continue;
        if (savingAllowed_ && row.storageSequence > 0)
            if (auto stored = storage_.message(b.id, row.id)) {
                row.storageSequence = stored->storageSequence;
                row.orderingTimestamp = stored->orderingTimestamp;
                row.historyOrder = stored->historyOrder;
                ++b.messagesContentRevision;
                recordChatActivity(b, *stored);
                continue;
            }
        recordChatActivity(b, row);
    }
    for (const auto &[id, key] : b.replayChatKeys)
        recordChatActivity(b, key.timestamp, key.sequence, key.time, id);
}
void Application::reviseMessages(Buffer &b) {
    b.messagesRevision = ++messageRevision_;
    if (b.kind != "mentions")
        ++mentionsLiveRevision_;
}
void Application::clearAvatar(Buffer &b, bool metadata) {
    auto state = channelAvatars_.find(b.id);
    if (state != channelAvatars_.end()) {
        if (state->second.request)
            avatarLoader_.cancel(state->second.request);
        channelAvatars_.erase(state);
    }
    if (!b.avatarPath.empty())
        avatarLoader_.remove(b.avatarPath);
    b.avatarPath.clear();
    if (metadata)
        b.avatar.clear();
}
void Application::clearWhoisMetadata() {
    clearAvatar(whoisAvatar_);
    auto &profile = model.whoisProfile;
    if (!profile.metadata.empty() || !profile.avatarPath.empty()) {
        profile.metadata.clear();
        profile.avatarPath.clear();
        ++profile.revision;
    }
}
void Application::rememberProfilePublication() {
    savedProfiles_.clear();
    for (const auto &config : model.servers) {
        if (config.profileConsent.empty() || config.profile.empty())
            continue;
        const bool revoke = config.profileConsent.starts_with('-');
        auto &fields = savedProfiles_[config.profileConsent.substr(revoke ? 1 : 0)];
        for (const auto &[key, value] : config.profile)
            fields.emplace(key, revoke ? string{} : value);
    }
    peersDirty_ = true;
}
void Application::updatePeers() {
    if (!std::exchange(peersDirty_, false))
        return;
    map<string, vector<string>> peers;
    for (const auto &[id, b] : model.buffers)
        if (b.kind == "query" && peers[b.server].size() < 1024)
            peers[b.server].push_back(b.target);
    for (const auto &[server, connection] : clients_) {
        const auto network = model.networks.find(server);
        if (network == model.networks.end() || network->second.state != "Ready")
            continue;
        const auto &n = network->second;
        try {
            auto &targets = peers[server];
            const auto sent = watchedPeers_.find(server);
            if (sent == watchedPeers_.end() || sent->second != targets) {
                connection->watchPeers(targets);
                watchedPeers_[server] = std::move(targets);
            }
            if (!n.caps.contains("batch") || !n.caps.contains("draft/metadata-2"))
                continue;
            const auto &profile = model.whoisProfile;
            if (profile.open && profile.server == server && profileLookup_ != profile.requestId &&
                profile.sessionGeneration == n.sessionGeneration &&
                irc::validNickname(profile.target)) {
                connection->readProfile(profile.target);
                profileLookup_ = profile.requestId;
            }
            const auto scope = profileScopes_.find(server);
            const auto config = std::ranges::find(model.servers, server, &ServerConfig::name);
            if (scope == profileScopes_.end() || scope->second.empty() ||
                config == model.servers.end() ||
                scope->second != profilePublicationScope(model, *config))
                continue;
            const auto saved = savedProfiles_.find(scope->second);
            if (saved != savedProfiles_.end() && sentProfiles_[server] != saved->second) {
                connection->publishProfile(saved->second);
                sentProfiles_[server] = saved->second;
            }
        } catch (const std::exception &e) {
            report(e.what(), server);
        }
    }
}
void Application::updateAvatars() {
    bool capacity = avatarLoader_.hasCapacity();
    auto update = [&](Buffer &b) {
        const auto &id = b.id;
        const auto network = model.networks.find(b.server);
        const bool eligible = model.settings.avatars && network != model.networks.end() &&
                              ((b.kind == "channel" && b.joined) ||
                               (b.kind == "query" && network->second.state == "Ready" &&
                                model.settings.avatarStyle != "none")) &&
                              network->second.caps.contains("batch") &&
                              network->second.caps.contains("draft/metadata-2");
        if (!eligible || usesNetworkProxy(model, b.server)) {
            clearAvatar(b, false);
            return;
        }
        if (b.avatar.empty() || channelAvatars_.contains(id))
            return;
        if (!capacity)
            return;
        auto &state = channelAvatars_[id];
        state.url = b.avatar;
        state.request = ++avatarSequence_;
        switch (avatarLoader_.request(state.request, state.url)) {
        case AvatarLoader::Admission::Full:
            channelAvatars_.erase(id);
            capacity = false;
            break;
        case AvatarLoader::Admission::Invalid:
            state.request = 0;
            break;
        case AvatarLoader::Admission::Queued:
            capacity = avatarLoader_.hasCapacity();
            break;
        }
    };
    for (auto &[id, b] : model.buffers)
        update(b);
    auto &profile = model.whoisProfile;
    const auto *query = profile.open && !whoisAvatar_.avatar.empty()
                            ? findBuffer(profile.server + "/" + fold(profile.server, profile.target))
                            : nullptr;
    const bool shared = query && query->kind == "query" && query->avatar == whoisAvatar_.avatar;
    if (profile.open && !whoisAvatar_.avatar.empty() && !shared &&
        std::ranges::any_of(profile.records, [&](const auto &record) {
            return fold(profile.server, record.nick) == fold(profile.server, profile.target);
        }))
        update(whoisAvatar_);
    else
        clearAvatar(whoisAvatar_, false);
    const auto &path = shared ? query->avatarPath : whoisAvatar_.avatarPath;
    if (profile.avatarPath != path) {
        profile.avatarPath = path;
        ++profile.revision;
    }
    if (!profile.open && (!profile.metadata.empty() || !whoisAvatar_.avatar.empty()))
        clearWhoisMetadata();
    for (auto &result : avatarLoader_.poll())
        finishAvatar(std::move(result));
}
void Application::finishAvatar(AvatarLoader::Result result) {
    auto state =
        std::find_if(channelAvatars_.begin(), channelAvatars_.end(), [&](const auto &entry) {
            return result.request && entry.second.request == result.request;
        });
    auto b = state == channelAvatars_.end() ? nullptr : findBuffer(state->first);
    if (!b && state != channelAvatars_.end() && state->first == whoisAvatar_.id)
        b = &whoisAvatar_;
    if (b && usesNetworkProxy(model, b->server)) {
        clearAvatar(*b, false);
        if (!result.path.empty())
            avatarLoader_.remove(result.path);
        return;
    }
    const auto network = b ? model.networks.find(b->server) : model.networks.end();
    if (b && b->avatar == state->second.url && model.settings.avatars &&
        network != model.networks.end() &&
        ((b->kind == "channel" && b->joined) ||
         (b->kind == "query" && network->second.state == "Ready" &&
          model.settings.avatarStyle != "none")) &&
        network->second.caps.contains("batch") &&
        network->second.caps.contains("draft/metadata-2")) {
        b->avatarPath = std::move(result.path);
        state->second.request = 0;
        if (b == &whoisAvatar_) {
            model.whoisProfile.avatarPath = b->avatarPath;
            ++model.whoisProfile.revision;
        }
    } else if (!result.path.empty())
        avatarLoader_.remove(result.path);
}
void Application::renameBuffer(string oldId, string target) {
    auto old = model.buffers.find(oldId);
    if (old == model.buffers.end())
        return;
    const string server = old->second.server, previous = old->second.target;
    const string id = server + "/" + fold(server, target);
    const bool room = old->second.kind == "channel";
    peersDirty_ |= old->second.kind == "query";
    auto joinIntent = [&] {
        if (!room)
            return;
        for (auto &config : model.servers) {
            if (config.name != server)
                continue;
            bool held =
                fold(server, previous) != fold(server, target) &&
                std::any_of(config.channels.begin(), config.channels.end(), [&](const auto &saved) {
                    return fold(server, saved) == fold(server, target);
                });
            for (auto channel = config.channels.begin(); channel != config.channels.end();) {
                if (fold(server, *channel) != fold(server, previous)) {
                    ++channel;
                } else if (held) {
                    channel = config.channels.erase(channel);
                } else {
                    *channel++ = target;
                    held = true;
                }
            }
        }
    };
    auto remapHistory = [&] {
        for (auto &[label, page] : historyPages_)
            if (page.buffer == oldId) {
                page.buffer = id;
                page.request.target = target;
            }
        if (auto session = historySessions_.find(server); session != historySessions_.end()) {
            auto &s = session->second;
            auto remapQueue = [&](auto &queue) {
                for (auto &buffer : queue)
                    if (buffer == oldId)
                        buffer = id;
                set<string> seen;
                std::erase_if(queue,
                              [&](const auto &buffer) { return !seen.insert(buffer).second; });
            };
            remapQueue(s.visible);
            remapQueue(s.background);
            remapQueue(s.seeds);
            for (auto &page : s.retries)
                if (page.buffer == oldId) {
                    page.buffer = id;
                    page.request.target = target;
                }
            if (s.refused.erase(oldId))
                s.refused.insert(id);
            auto advertised = s.advertised.extract(fold(server, previous));
            if (!advertised.empty()) {
                advertised.key() = fold(server, target);
                advertised.mapped().name = target;
                const auto existing = s.advertised.find(advertised.key());
                if (existing == s.advertised.end())
                    s.advertised.insert(std::move(advertised));
                else if (std::pair{markerTime(existing->second.time),
                                   markerFraction(existing->second.time)} <
                         std::pair{markerTime(advertised.mapped().time),
                                   markerFraction(advertised.mapped().time)})
                    existing->second = std::move(advertised.mapped());
            }
        }
    };
    if (searchJump_ && searchJump_->sourceBuffer == oldId)
        cancelSearchJump();
    std::erase_if(searchRequests_, [&](const auto &entry) { return entry.second.source == oldId; });
    if (model.bufferWillRename)
        model.bufferWillRename(oldId, id);
    if (oldId == id) {
        old->second.target = target;
        old->second.title = target;
        ++mentionsLiveRevision_;
        joinIntent();
        remapHistory();
        if (model.bufferRenamed)
            model.bufferRenamed(oldId, id);
        return;
    }
    string storedMarker;
    if (savingAllowed_)
        storedMarker = storage_.renameBuffer(oldId, id);
    auto source = std::move(old->second);
    for (auto &row : source.messages)
        row.handoff.reset();
    model.buffers.erase(old);
    for (auto &[bufferId, retained] : model.buffers)
        if (retained.searchSource == oldId)
            retained.searchSource = id;
    auto dest = model.buffers.find(id);
    if (dest == model.buffers.end()) {
        source.id = id;
        source.target = target;
        source.title = target;
        dest = model.buffers.emplace(id, std::move(source)).first;
    } else {
        auto &b = dest->second;
        b.chatReplaySequences.merge(source.chatReplaySequences);
        for (auto &[messageId, key] : source.replayChatKeys) {
            const bool liveDuplicate =
                !b.replayChatKeys.contains(messageId) &&
                std::any_of(b.messages.begin(), b.messages.end(),
                            [&](const auto &row) { return row.id == messageId && !row.history; });
            if (!liveDuplicate) {
                auto [entry, inserted] = b.replayChatKeys.try_emplace(messageId, std::move(key));
                if (!inserted &&
                    (key.timestamp > entry->second.timestamp ||
                     (key.timestamp == entry->second.timestamp &&
                      (markerFraction(key.time) > markerFraction(entry->second.time) ||
                       (markerFraction(key.time) == markerFraction(entry->second.time) &&
                        key.sequence > entry->second.sequence)))))
                    entry->second = std::move(key);
            }
        }
        if (source.joined || !b.joined) {
            clearAvatar(b);
            b.avatar = std::move(source.avatar);
            b.avatarPath = std::move(source.avatarPath);
        } else
            clearAvatar(source);
        {
            std::map<std::string_view, Message *> seen;
            for (auto &m : b.messages)
                seen.emplace(m.id, &m);
            reviseMessages(b);
            for (auto &m : source.messages) {
                auto duplicate = seen.find(m.id);
                if (duplicate != seen.end()) {
                    auto &keep = *duplicate->second;
                    keep.own = keep.own || m.own;
                    keep.previewOrigin = std::max(keep.previewOrigin, m.previewOrigin);
                    keep.mention |= m.mention;
                    if (keep.mentionNick.empty())
                        keep.mentionNick = std::move(m.mentionNick);
                    keep.pending = keep.pending && m.pending;
                    if (m.sendStatus == SendStatus::Confirmed ||
                        (keep.sendStatus != SendStatus::Confirmed &&
                         (m.sendStatus == SendStatus::Sent ||
                          (keep.sendStatus != SendStatus::Sent &&
                           m.sendStatus == SendStatus::Queued) ||
                          (keep.sendStatus == SendStatus::None &&
                           m.sendStatus == SendStatus::Unknown))))
                        keep.sendStatus = m.sendStatus;
                    if (!m.history || !keep.history)
                        b.chatReplaySequences.erase(keep.storageSequence);
                    if (!m.history && !source.replayChatKeys.contains(m.id))
                        b.replayChatKeys.erase(m.id);
                    if (keep.activity == ActivityKind::None)
                        keep.activity = m.activity;
                    if (keep.timestamp == 0) {
                        keep.timestamp = m.timestamp;
                        keep.time = m.time;
                        keep.timestampFromHistory = m.timestampFromHistory || m.history;
                    }
                    if (keep.timestamp > 0 && keep.timestamp == m.timestamp &&
                        (m.timestampFromHistory || m.history))
                        keep.timestampFromHistory = true;
                    if (keep.reply.empty())
                        keep.reply = m.reply;
                    if (keep.label.empty())
                        keep.label = m.label;
                    if (keep.text.empty())
                        keep.text = std::move(m.text);
                    keep.deleted = keep.deleted || m.deleted;
                    if (keep.deleted) {
                        keep.text.clear();
                        keep.reactions.clear();
                    } else
                        for (const auto &[emoji, nicks] : m.reactions)
                            for (const auto &nick : nicks) {
                                auto &users = keep.reactions[emoji];
                                if (std::none_of(users.begin(), users.end(), [&](const auto &user) {
                                        return fold(server, user) == fold(server, nick);
                                    }))
                                    users.push_back(nick);
                            }
                    if (b.kind != "search")
                        --messageCount_;
                    continue;
                }
                b.messages.push_back(std::move(m));
                seen.emplace(b.messages.back().id, &b.messages.back());
            }
        }
        std::stable_sort(b.messages.begin(), b.messages.end(), historyMessageLess);
        restoreDraft(b, source.draft);
        if (!storedMarker.empty()) {
            b.readMarker = std::move(storedMarker);
        } else if (b.readMarker.empty()) {
            b.readMarker = std::move(source.readMarker);
        } else if (!source.readMarker.empty() && b.readMarker != source.readMarker) {
            const auto current = loadedMessageReadPosition(b, b.readMarker);
            const auto candidate = loadedMessageReadPosition(b, source.readMarker);
            if (candidate && (!current || *candidate > *current))
                b.readMarker = std::move(source.readMarker);
        }
        if (source.joined) {
            b.topic = std::move(source.topic);
            b.nicks = std::move(source.nicks);
            b.typing = std::move(source.typing);
        } else {
            for (auto &nick : source.nicks)
                if (std::none_of(b.nicks.begin(), b.nicks.end(), [&](const auto &n) {
                        return fold(server, n.name) == fold(server, nick.name);
                    }))
                    b.nicks.push_back(std::move(nick));
            for (const auto &[nick, time] : source.typing)
                b.typing[nick] = std::max(b.typing[nick], time);
        }
        b.joined = b.joined || source.joined;
        b.loading = b.loading || source.loading;
        b.initialHistorySync = std::max(b.initialHistorySync, source.initialHistorySync);
        if (b.conversationNotificationLevel() == NotificationLevel::Inherit)
            b.setConversationNotificationLevel(source.conversationNotificationLevel());
        b.archived = b.archived && source.archived;
        b.target = target;
        b.title = target;
    }
    if (activityStatusBuffer_ == oldId)
        activityStatusBuffer_ = id;
    if (effectiveNotificationLevel(model.settings, dest->second) == NotificationLevel::Muted)
        clearActivityStatus(id);
    if (savingAllowed_)
        storage_.loadHistoryState(dest->second);
    remapHistory();
    auto moveKey = [&](auto &values) {
        auto node = values.extract(oldId);
        if (!node.empty()) {
            node.key() = id;
            values.erase(id);
            values.insert(std::move(node));
        }
    };
    moveKey(channelAvatars_);
    moveKey(namesCache_);
    moveKey(model.settings.channelPresence);
    moveKey(model.settings.bufferFools);
    moveKey(model.settings.messageLayouts);
    const bool sidebarChanged = model.settings.sidebar.remapBuffer(oldId, id);
    const bool pinsChanged =
        std::find(model.settings.pinnedBuffers.begin(), model.settings.pinnedBuffers.end(),
                  oldId) != model.settings.pinnedBuffers.end();
    auto &pins = model.settings.pinnedBuffers;
    bool pinned = false;
    std::erase_if(pins, [&](string &pin) {
        if (pin != oldId && pin != id)
            return false;
        if (pinned)
            return true;
        pin = id;
        pinned = true;
        return false;
    });
    if (auto unsaved = unsavedSources_.find(oldId); unsaved != unsavedSources_.end()) {
        auto source = std::move(unsaved->second);
        unsavedSources_.erase(unsaved);
        auto &destination = unsavedSources_[id];
        destination.id = id;
        destination.server = server;
        destination.target = target;
        destination.title = target;
        destination.kind = source.kind;
        for (auto &row : source.messages)
            if (std::none_of(destination.messages.begin(), destination.messages.end(),
                             [&](const auto &other) { return row.id == other.id; }))
                destination.messages.push_back(std::move(row));
    }
    ++mentionsLiveRevision_;
    if (requestedHistory_.erase(oldId))
        requestedHistory_.insert(id);
    if (namesInProgress_.erase(oldId))
        namesInProgress_.insert(id);
    for (auto i = pending_.begin(); i != pending_.end();) {
        if (i->second.buffer != oldId) {
            ++i;
            continue;
        }
        auto node = pending_.extract(i++);
        node.mapped().buffer = id;
        node.key() = id + "\n" + node.mapped().id;
        pending_.insert(std::move(node));
    }
    for (auto &[label, queued] : queuedSends_)
        if (queued.buffer == oldId) {
            queued.buffer = id;
            queued.handoff.reset();
        }
    for (auto &send : waitingSends_)
        if (send.buffer == oldId)
            send.buffer = id;
    for (auto i = activity_.begin(); i != activity_.end();) {
        if (!i->first.starts_with(oldId + "\n")) {
            ++i;
            continue;
        }
        auto node = activity_.extract(i++);
        auto &times = activity_[id + node.key().substr(oldId.size())];
        times.insert(times.end(), node.mapped().begin(), node.mapped().end());
        std::sort(times.begin(), times.end());
        while (times.size() > 5)
            times.pop_front();
    }
    for (auto &[label, route] : activeHistory_)
        if (route == oldId)
            route = id;
    for (auto &[label, route] : initialHistory_)
        if (route == oldId)
            route = id;
    for (auto &[command, origin] : commandOrigins_)
        if (origin.buffer == oldId)
            origin.buffer = id;
    if (model.channelTools.buffer == oldId) {
        invalidateChannelTools("Channel identity changed; reopen channel tools");
        model.channelTools.open = false;
    }
    for (auto &[key, value] : model.settings.workspace) {
        if (value == oldId &&
            (key == "visible_buffers" || key.starts_with("last_buffer:") ||
             (!key.empty() && std::all_of(key.begin(), key.end(),
                                          [](unsigned char c) { return c >= '0' && c <= '9'; }))))
            value = id;
    }
    const auto remapAction = [&](Action &action) {
        if (action.buffer == oldId) {
            action.buffer = id;
            action.handoff.reset();
        }
        if (action.type == "sidebar-move-chat" && action.text == oldId)
            action.text = id;
    };
    for (auto &action : model.actions)
        remapAction(action);
    for (size_t i = nextAction_; i < activeActions_.size(); ++i)
        remapAction(activeActions_[i]);
    if (model.activeBuffer == oldId)
        model.activeBuffer = id;
    if (model.pendingSourceJump.buffer == oldId) {
        model.pendingSourceJump.buffer.clear();
        model.pendingSourceJump.message.clear();
        ++model.pendingSourceJump.revision;
    }
    for (auto &[key, group] : presenceGroups_) {
        for (auto &e : group.events)
            if (e.server == server && fold(server, e.target) == fold(server, previous))
                e.target = target;
    }
    for (auto &e : model.effects)
        if (e.server == server && fold(server, e.target) == fold(server, previous))
            e.target = target;
    recount(dest->second);
    repairChatActivity(dest->second);
    joinIntent();
    if (model.bufferRenamed)
        model.bufferRenamed(oldId, id);
    if ((pinsChanged || sidebarChanged) && savingAllowed_)
        storage_.saveSettings(model.settings);
}
Buffer *Application::findBuffer(const string &id) {
    auto i = model.buffers.find(id.empty() ? model.activeBuffer : id);
    return i == model.buffers.end() ? nullptr : &i->second;
}
NetworkClient *Application::client(const string &server) {
    auto i = clients_.find(server);
    return i == clients_.end() ? nullptr : i->second.get();
}
string Application::localId() { return idPrefix_ + std::to_string(++sequence_); }
void Application::adoptSojuProfiles() {
    const auto samePassword = [this](const ServerConfig &a, const ServerConfig &b) {
        if (a.passwordRef == b.passwordRef)
            return a.password == b.password;
        if ((a.passwordRef.empty() && a.password.empty()) ||
            (b.passwordRef.empty() && b.password.empty()))
            return false;
        try {
            return Storage::serverPassword(a, credentialStop_) ==
                   Storage::serverPassword(b, credentialStop_);
        } catch (const std::exception &) {
            return false;
        }
    };
    for (auto &s : model.servers) {
        if (s.bouncer != "soju" || !s.sojuParent.empty())
            continue;
        const auto identity = std::find_if(model.identities.begin(), model.identities.end(),
                                           [&](const auto &i) { return i.name == s.identity; });
        if (identity != model.identities.end() && identity->username.find('/') == string::npos)
            s.sojuAccount = true;
    }
    for (auto &s : model.servers) {
        if (!s.sojuParent.empty() || !s.bouncer.starts_with("soju:") || s.trustedCertificate ||
            s.proxy)
            continue;
        vector<string> matches;
        for (const auto &parent : model.servers)
            if (parent.sojuAccount && parent.name != s.name && parent.host == s.host &&
                parent.port == s.port && parent.tls == s.tls && parent.identity == s.identity &&
                parent.sasl == s.sasl && samePassword(parent, s))
                matches.push_back(parent.name);
        if (matches.size() != 1)
            continue;
        const auto duplicates =
            std::count_if(model.servers.begin(), model.servers.end(), [&](const auto &other) {
                return other.bouncer == s.bouncer && other.host == s.host && other.port == s.port &&
                       other.tls == s.tls && other.identity == s.identity && other.sasl == s.sasl &&
                       samePassword(other, s);
            });
        if (duplicates != 1)
            continue;
        const string id = s.bouncer.substr(5);
        const bool occupied =
            std::any_of(model.servers.begin(), model.servers.end(), [&](const auto &other) {
                return other.name != s.name && other.sojuParent == matches.front() &&
                       other.sojuNetworkId == id;
            });
        if (!occupied) {
            s.sojuParent = matches.front();
            s.sojuNetworkId = id;
            s.password.clear();
            s.passwordRef.clear();
        }
    }
}
void Application::disconnect(string server) {
    sojuSuspended_.insert(server);
    vector<string> children;
    for (const auto &s : model.servers)
        if (s.sojuParent == server)
            children.push_back(s.name);
    children.push_back(server);
    for (const auto &name : children) {
        stopClient(name);
        invalidateDcc(name);
        clients_.erase(name);
        away_.erase(name);
        pendingLinkChannels_.erase(name);
        watchedPeers_.erase(name);
        sentProfiles_.erase(name);
        profileScopes_.erase(name);
        if (model.whoisProfile.server == name)
            clearWhoisMetadata();
        for (auto &[id, b] : model.buffers)
            if (b.server == name && b.kind == "query") {
                b.peerPresence = PeerPresence::Unknown;
                b.profileName.clear();
                clearAvatar(b);
            }
        auto runtime = model.networks.find(name);
        if (runtime != model.networks.end()) {
            auto &n = runtime->second;
            n.state = "Disconnected";
            n.error.clear();
            n.certificateChallenge.reset();
            n.retrying = false;
            n.firstChannel.clear();
            n.firstChannelError.clear();
            n.fileHost.clear();
            n.saslAuthenticated = false;
            n.sojuSessionKey.clear();
            n.sojuDiscoveryComplete = false;
            n.sojuMutationSucceeded = false;
            if (n.sojuMutationPending)
                n.sojuMutationError = "Disconnected before management acknowledgement";
            n.sojuMutationPending = false;
            ++n.sessionGeneration;
            ++n.transportGeneration;
            n.prefixModes = "(ov)@+";
            n.channelModeTypes = "b,k,l,imnpst";
            n.banExceptionMode = 'e';
            n.inviteExceptionMode = 'I';
            invalidateChannelDirectory(name);
            if (model.whoisProfile.server == name)
                finishWhois("Connection closed before WHOIS completed");
            if (model.channelTools.server == name) {
                invalidateChannelTools("Connection closed");
                model.channelTools.open = false;
            }
        }
        sojuMutations_.erase(name);
        sojuCatalogSeen_.erase(name);
        sojuCatalogBatch_.erase(name);
    }
}
void Application::retireSoju(const string &parent, const string &id) {
    vector<string> retired;
    for (const auto &s : model.servers)
        if (s.sojuParent == parent && s.sojuNetworkId == id)
            retired.push_back(s.name);
    for (const auto &name : retired) {
        sojuRetired_.insert(name);
        disconnect(name);
        model.networks.erase(name);
        std::erase_if(model.servers, [&](const auto &s) { return s.name == name; });
    }
}
void Application::synchronizeSoju(const string &parent) {
    if (shuttingDown_ || sojuSuspended_.contains(parent))
        return;
    auto config = std::find_if(model.servers.begin(), model.servers.end(),
                               [&](const auto &s) { return s.name == parent && s.sojuAccount; });
    auto live = model.networks.find(parent);
    if (config == model.servers.end() || live == model.networks.end() ||
        live->second.state != "Ready" || !live->second.sojuDiscoveryComplete)
        return;
    if (config->sasl.empty())
        return;
    auto identity = std::find_if(model.identities.begin(), model.identities.end(),
                                 [&](const auto &i) { return i.name == config->identity; });
    if (identity == model.identities.end() ||
        live->second.sojuSessionKey != sojuSessionKey(*config, *identity))
        return;
    vector<string> attach;
    for (const auto &[id, info] : live->second.sojuNetworks) {
        auto child = std::find_if(model.servers.begin(), model.servers.end(), [&](const auto &s) {
            return s.sojuParent == parent && s.sojuNetworkId == id;
        });
        if (child == model.servers.end()) {
            ServerConfig created;
            do {
                created.name = "soju-child-" + localId();
            } while (std::any_of(model.servers.begin(), model.servers.end(),
                                 [&](const auto &s) { return s.name == created.name; }) ||
                     model.networks.contains(created.name));
            created.host.clear();
            created.identity.clear();
            created.sojuParent = parent;
            created.sojuNetworkId = id;
            created.bouncer = "soju:" + id;
            model.servers.push_back(std::move(created));
            child = std::prev(model.servers.end());
        }
        if (child->sojuEnabled && !sojuSuspended_.contains(child->name) && !client(child->name))
            attach.push_back(child->name);
    }
    for (const auto &name : attach)
        connect(name);
}
void Application::connect(string name, string origin) {
    sojuSuspended_.erase(name);
    auto config = std::find_if(model.servers.begin(), model.servers.end(),
                               [&](const auto &s) { return s.name == name; });
    if (config == model.servers.end()) {
        report("Unknown server: " + string(serverDisplayName(model, name)), name, origin);
        return;
    }
    auto effective = effectiveConnection(model, *config);
    ServerConfig resolved = effective.child ? std::move(*effective.child) : *config;
    const auto *identity = effective.identity;
    if (resolved.sojuAccount) {
        vector<string> children;
        for (const auto &s : model.servers)
            if (s.sojuParent == name)
                children.push_back(s.name);
        for (const auto &child : children) {
            const bool alreadySuspended = sojuSuspended_.contains(child);
            disconnect(child);
            if (!alreadySuspended)
                sojuSuspended_.erase(child);
        }
    }
    if (!resolved.sojuParent.empty()) {
        const auto *parent = effective.parent;
        if (!resolved.sojuEnabled || !parent)
            return;
        if (parent->sasl.empty()) {
            auto &network = model.networks[name];
            network.state = "Failed";
            network.error = "This Soju account is set to management only. Configure SASL to attach "
                            "IRC networks.";
            report(network.error, name, origin);
            return;
        }
        const auto control = model.networks.find(parent->name);
        if (control == model.networks.end() || control->second.state != "Ready" ||
            !control->second.sojuDiscoveryComplete ||
            !control->second.sojuNetworks.contains(resolved.sojuNetworkId))
            return;
        if (!identity || control->second.sojuSessionKey != sojuSessionKey(*parent, *identity))
            return;
    }
    if (!identity) {
        report("Unknown identity: " + resolved.identity, name, origin);
        return;
    }
    const string scope = profilePublicationScope(model, *config);
    if (client(name))
        disconnect(name);
    sojuSuspended_.erase(name);
    profileScopes_[name] = scope;
    auto &n = model.networks[name];
    n.name = name;
    n.nick = identity->nick;
    n.error.clear();
    n.certificateChallenge.reset();
    n.state = "Connecting";
    n.proxiedTransport = resolved.proxy.has_value();
    n.retrying = false;
    n.firstChannel.clear();
    n.firstChannelError.clear();
    n.caps.clear();
    n.clientTagDeny.clear();
    ++n.sessionGeneration;
    ++n.transportGeneration;
    invalidateChannelDirectory(name);
    n.fileHost.clear();
    n.saslAuthenticated = false;
    n.sojuDiscoveryComplete = false;
    n.sojuNetworks.clear();
    sojuCatalogSeen_.erase(name);
    sojuCatalogBatch_.erase(name);
    n.sojuMutationSucceeded = false;
    n.sojuSessionKey = sojuSessionKey(resolved, *identity);
    buffer(name, "*server*", "server");
    try {
        const bool sendPass = !resolved.sojuAccount || resolved.sasl.empty();
        if (!model.credentialMigrationError.empty() &&
            ((sendPass && !resolved.password.empty()) ||
             (resolved.sasl == "PLAIN" && !identity->password.empty())))
            throw std::runtime_error(model.credentialMigrationError);
        if (sendPass && !resolved.passwordRef.empty())
            resolved.password = Storage::serverPassword(resolved, credentialStop_);
        auto credentials = *identity;
        if (resolved.sasl == "PLAIN" && !credentials.passwordRef.empty())
            credentials.password = Storage::identityPassword(credentials, credentialStop_);
        auto c = std::make_unique<NetworkClient>(resolved, credentials, sendReady_);
        c->start();
        clients_[name] = std::move(c);
    } catch (const std::exception &e) {
        n.state = "Failed";
        n.error = e.what();
        report(n.error, name, origin);
    }
}
void Application::updateIdleAway(const string &server) {
    const auto runtime = model.networks.find(server);
    auto *connection = client(server);
    if (!connection || runtime == model.networks.end() || runtime->second.state != "Ready")
        return;
    auto away = away_.find(server);
    if (away != away_.end() && away->second == AwayState::Manual)
        return;
    const bool idle = desktopIdle_ && model.settings.idleAwayMinutes > 0;
    if (idle == (away != away_.end()))
        return;
    if (away != away_.end() && away->second == AwayState::ManualBack) {
        away_.erase(away);
        return;
    }
    if (idle && std::ranges::any_of(model.servers, [&](const auto &profile) {
            return profile.name == server && profile.sojuAccount;
        }))
        return;
    try {
        connection->command(idle ? string("AWAY :") + idleAwayReason : "AWAY");
        if (idle)
            away_.emplace(server, AwayState::Automatic);
        else
            away_.erase(away);
    } catch (const std::exception &error) {
        report(error.what(), server);
    }
}

void Application::openIrcLink(const Action &action) {
    auto destination = irc::parseLink(action.text);
    const auto *profile = destination ? ircLinkProfile(model, *destination) : nullptr;
    if (!profile || profile->name != action.buffer) {
        report("The saved network changed. Open the IRC link again.");
        return;
    }
    const auto identity = std::ranges::find(model.identities, profile->identity, &Identity::name);
    if (identity == model.identities.end()) {
        report("The saved network has no usable identity.", profile->name);
        return;
    }
    checkLinkedCertificate(model, *profile);
    const auto server = profile->name;
    const auto runtime = model.networks.find(server);
    const bool matching = runtime != model.networks.end() && client(server) &&
                          runtime->second.sojuSessionKey == sojuSessionKey(*profile, *identity);
    if (!matching || (runtime->second.state != "Ready" && runtime->second.state != "Connecting" &&
                      runtime->second.state != "Registering" && !runtime->second.retrying))
        connect(server);
    model.activeBuffer = buffer(server, "*server*", "server").id;
    if (destination->channels.empty() || !client(server))
        return;
    auto &targets = pendingLinkChannels_[server];
    for (auto &target : destination->channels)
        if (targets.size() < 32 && std::ranges::find(targets, target) == targets.end())
            targets.push_back(std::move(target));
    if (model.networks.at(server).state == "Ready")
        joinLinkedChannels(server, false);
}

void Application::joinLinkedChannels(const string &server, bool autoJoining) {
    auto targets = pendingLinkChannels_.extract(server);
    auto *connection = client(server);
    if (targets.empty() || !connection)
        return;
    const auto saved = std::ranges::find(model.servers, server, &ServerConfig::name);
    bool focus = model.activeBuffer == server + "/*server*";
    set<string> joined;
    for (const auto &target : targets.mapped()) {
        if (!channel(server, target)) {
            report("Unsupported channel type in IRC link: " + target, server);
            continue;
        }
        if (!joined.insert(fold(server, target)).second)
            continue;
        auto &chat = buffer(server, target, "channel");
        chat.archived = false;
        if (focus) {
            model.activeBuffer = chat.id;
            focus = false;
        }
        if (!chat.joined &&
            !(autoJoining && saved != model.servers.end() &&
              std::ranges::any_of(saved->channels, [&](const auto &configured) {
                  return fold(server, configured) == fold(server, target);
              })))
            try {
                connection->command("JOIN " + target);
            } catch (const std::exception &error) {
                report(error.what(), server);
            }
    }
}

void Application::stopClient(string server) {
    invalidateDcc(server);
    auto *c = client(server);
    if (c)
        c->stop();
    cancelHistorySession(server);
    if (deferredHistoryEnd_ && deferredHistoryEnd_->server == server)
        deferredHistoryEnd_.reset();
    if (auto batch = clientEvents_.extract(server)) {
        auto &pending = batch.mapped();
        for (; pending.next < pending.events.size(); ++pending.next)
            reduceClientEvent(pending.events[pending.next]);
    }
    if (!c)
        return;
    for (const auto &event : c->poll())
        reduceClientEvent(event);
    Event failed;
    failed.server = server;
    failed.tags["unconfirmed"] = "1";
    failed.tags["queued-unconfirmed"] = "1";
    failSends(failed, "Connection closed before the send reached pending history");
}
void Application::clearActivityStatus(const string &buffer) {
    if (activityStatusBuffer_ != buffer)
        return;
    activityStatusBuffer_.clear();
    if (model.status.starts_with(activityStatusPrefix))
        model.status.clear();
}
void Application::report(const string &text, const string &server, const string &origin) {
    activityStatusBuffer_.clear();
    model.status = text;
    string name = server;
    if (name.empty() && !model.servers.empty())
        name = model.servers.front().name;
    auto destination = origin.empty() ? nullptr : findBuffer(origin);
    if (destination && (destination->kind == "mentions" || destination->kind == "summary"))
        destination = nullptr;
    auto &b = destination ? *destination : buffer(name, "*server*", "server");
    Message m;
    m.id = localId();
    m.nick = "BlastIRC";
    m.text = text;
    m.timestamp = epoch();
    m.arrival = model.now;
    m.presence = true;
    b.messages.push_back(std::move(m));
    if (b.kind != "search")
        ++messageCount_;
}
bool Application::store(Buffer &b, Message &m, bool update, const string &completedSend,
                        bool confirmed) {
    if (b.kind == "search" || b.kind == "mentions" || b.kind == "summary")
        return false;
    if (update)
        ++b.messagesContentRevision;
    ++mentionsLiveRevision_;
    if (m.outboxStoreBlocked)
        return false;
    auto remember = [&] {
        // Own-send recovery is backed by queued_sends, not the incoming-source retry cache.
        if (m.own)
            return;
        auto &source = unsavedSources_[b.id];
        source.id = b.id;
        source.server = b.server;
        source.target = b.target;
        source.title = b.title;
        source.kind = b.kind;
        std::erase_if(source.messages, [&](const auto &row) { return row.id == m.id; });
        source.messages.push_back(m);
    };
    if (!savingAllowed_) {
        remember();
        return false;
    }
    try {
        const size_t parts = completedSend.empty() ? 0 : queuedSends_.at(completedSend).parts;
        const bool retired =
            update ? storage_.update(b.id, m, completedSend, parts, confirmed, &b,
                                     &m.storageSequence, &m.historyOrder, &m.orderingTimestamp)
                   : storage_.append(b.id, m, completedSend, parts, confirmed, &b,
                                     &m.storageSequence, &m.historyOrder, &m.orderingTimestamp);
        if (applyingHistory_)
            historyCanonicalId_ = m.id;
        if (!applyingHistory_)
            if (auto source = unsavedSources_.find(b.id); source != unsavedSources_.end())
                std::erase_if(source->second.messages,
                              [&](const auto &row) { return row.id == m.id; });
        return completedSend.empty() || retired;
    } catch (const std::exception &e) {
        if (applyingHistory_)
            throw;
        remember();
        report(e.what(), b.server);
        return false;
    }
}
void Application::captureHistoryRow(Buffer &buffer, Message &row) {
    if (!applyingHistory_)
        return;
    if (const auto position = storage_.messagePosition(buffer.id, row.id)) {
        if (row.storageSequence != position->first || row.historyOrder != position->second)
            ++buffer.messagesContentRevision;
        row.storageSequence = position->first;
        row.historyOrder = position->second;
    } else {
        // A retained RAM row may have been pruned; only this returned event re-materializes it.
        store(buffer, row, true);
    }
    historyCanonicalId_ = row.id;
}
void Application::restoreDraft(Buffer &b, const string &text, bool distinctSubmission) {
    // Separate submissions may equal the new draft; only buffer-merging callers deduplicate text.
    if (text.empty() || (!distinctSubmission && b.draft == text))
        return;
    b.draft = b.draft.empty() ? text : text + "\n" + b.draft;
}
bool Application::recoverQueuedSends(const Event &e, const string &reason) {
    vector<string> labels;
    for (const auto &[label, queued] : queuedSends_) {
        const auto *b = findBuffer(queued.buffer);
        if (!label.starts_with(outboxLabelPrefix) && b && b->server == e.server &&
            (e.label.empty()
                 ? (flag(e, "queued-unconfirmed") || (queued.preserveRaw && flag(e, "unconfirmed")))
                 : submissionPart(e.label, label)))
            labels.push_back(label);
    }
    // restoreDraft prepends: recover newest first to retain original submission order.
    std::sort(labels.begin(), labels.end(), [&](const auto &a, const auto &b) {
        return queuedSends_.at(a).order > queuedSends_.at(b).order;
    });
    for (const auto &label : labels) {
        auto &queued = queuedSends_.at(label);
        auto &b = *findBuffer(queued.buffer);
        if (!queued.recovered) {
            restoreDraft(b, queued.text, true);
            queued.recovered = true;
            bool revised = false;
            for (auto m = b.messages.begin(); m != b.messages.end();) {
                if (!m->own || !m->id.starts_with("local:") || !submissionPart(m->label, label)) {
                    ++m;
                    continue;
                }
                failedLabels_[m->label] = model.now;
                pending_.erase(b.id + "\n" + m->id);
                std::erase_if(model.effects, [&](const auto &effect) {
                    return effect.id == m->id && effect.server == b.server;
                });
                if (!revised) {
                    reviseMessages(b);
                    revised = true;
                }
                m = b.messages.erase(m);
                --messageCount_;
            }
            failedLabels_[label] = model.now;
            failedSubmissions_[label] = model.now;
        }
        if (savingAllowed_)
            try {
                storage_.recoverSend(b, label);
                queuedSends_.erase(label);
            } catch (const std::exception &error) {
                report(error.what(), b.server);
            }
        else
            queuedSends_.erase(label);
        model.status = "Send failed: " + reason;
    }
    return !labels.empty();
}
string Application::confirmQueuedSend(const Buffer &b, const string &label) {
    if (label.empty())
        return {};
    for (auto &[submission, queued] : queuedSends_)
        if (!queued.recovered && queued.buffer == b.id && submissionPart(label, submission)) {
            queued.confirmed.insert(label);
            return queued.complete && queued.parts && queued.confirmed.size() == queued.parts
                       ? submission
                       : string{};
        }
    return {};
}
bool Application::failedSubmission(const string &label) const {
    return !label.empty() &&
           std::any_of(failedSubmissions_.begin(), failedSubmissions_.end(),
                       [&](const auto &failed) { return submissionPart(label, failed.first); });
}
bool Application::keepUncertainSends(const Event &e) {
    if (!e.label.empty() && !e.label.starts_with(outboxLabelPrefix))
        return false;
    bool found = !e.label.empty();
    for (auto &[id, b] : model.buffers) {
        if (b.server != e.server)
            continue;
        for (auto &row : b.messages) {
            if (!row.own || !row.label.starts_with(outboxLabelPrefix) ||
                (!e.label.empty() && row.label != e.label))
                continue;
            const auto key = id + "\n" + row.id;
            if (row.sendStatus != SendStatus::Queued &&
                !(row.sendStatus == SendStatus::Sent &&
                  (!e.label.empty() || pending_.contains(key))) &&
                !(row.sendStatus == SendStatus::Unknown && row.pending))
                continue;
            row.pending = false;
            row.sendStatus = SendStatus::Unknown;
            ++b.messagesContentRevision;
            pending_.erase(key);
            store(b, row, true);
            found = true;
        }
    }
    std::erase_if(waitingSends_, [&](const auto &send) {
        const auto *b = findBuffer(send.buffer);
        if (!b || b->server != e.server || (!e.label.empty() && e.label != send.label))
            return false;
        const auto row = std::ranges::find(b->messages, send.label, &Message::id);
        return row != b->messages.end() && row->sendStatus == SendStatus::Unknown;
    });
    return found;
}
bool Application::failSends(const Event &e, const string &reason) {
    if (!e.label.empty() && (failedLabels_.contains(e.label) || failedSubmission(e.label)))
        return true;
    const bool retained = keepUncertainSends(e);
    if (e.label.starts_with(outboxLabelPrefix))
        return true;
    bool restored = recoverQueuedSends(e, reason) || retained;
    for (auto &[id, b] : model.buffers)
        if (b.server == e.server && b.kind != "search") {
            vector<Message> failed;
            for (auto m = b.messages.begin(); m != b.messages.end();) {
                const bool match =
                    m->own && m->id.starts_with("local:") &&
                    !m->label.starts_with(outboxLabelPrefix) &&
                    (!e.label.empty() ? m->label == e.label
                                      : flag(e, "unconfirmed") &&
                                            (m->pending || m->sendStatus == SendStatus::Queued));
                if (!match) {
                    ++m;
                    continue;
                }
                if (failed.empty())
                    reviseMessages(b);
                failed.push_back(std::move(*m));
                m = b.messages.erase(m);
                --messageCount_;
            }
            if (failed.empty())
                continue;
            restored = true;
            string recovered;
            for (const auto &m : failed) {
                if (!recovered.empty())
                    recovered += '\n';
                const auto original = e.tags.find("original-text");
                recovered += m.label == e.label && original != e.tags.end()
                                 ? original->second
                                 : (m.action ? "/me " : "") + m.text;
            }
            restoreDraft(b, recovered, true);
            string cleanupError;
            for (const auto &m : failed) {
                pending_.erase(id + "\n" + m.id);
                if (!m.label.empty())
                    failedLabels_[m.label] = model.now;
                std::erase_if(model.effects, [&](const auto &effect) {
                    return effect.id == m.id && effect.server == b.server;
                });
                if (savingAllowed_)
                    try {
                        storage_.eraseMessage(id, m.id);
                    } catch (const std::exception &error) {
                        cleanupError = error.what();
                    }
            }
            Message notice;
            notice.id = localId();
            notice.nick = "BlastIRC";
            notice.presence = true;
            notice.timestamp = epoch();
            notice.arrival = model.now;
            notice.text = "Send not confirmed; text restored to draft — " + reason;
            insert(b, std::move(notice));
            model.status = "Send failed: " + reason;
            if (!cleanupError.empty())
                report("Failed-send cleanup: " + cleanupError, b.server);
        }
    return restored;
}
void Application::effect(Event e, const Buffer &b) {
    if (e.history || !visible(b) || (!e.own && isFool(model, b.server, e.nick)))
        return;
    if (b.kind == "server" && (e.type == "message" || e.type == "notice" || e.type == "action"))
        return;
    e.target = b.target;
    e.server = b.server;
    e.silent = e.silent ||
               (e.type != "state" && !permitsNotification(
                                         effectiveNotificationLevel(model.settings, b),
                                         e.type == "mention", true));
    model.effects.push_back(std::move(e));
}
void Application::activity(const Buffer &b, const Message &m) {
    if (b.kind == "search" || m.presence || m.deleted || m.timestamp <= 0 || m.nick.empty())
        return;
    activity(b, m.nick, m.timestamp);
}
void Application::activity(const Buffer &b, std::string_view nick, int64_t timestamp) {
    auto &times = activity_[b.id + "\n" + fold(b.server, nick)];
    if (times.size() == 5 && timestamp <= times.front())
        return;
    auto p = std::upper_bound(times.begin(), times.end(), timestamp);
    times.insert(p, timestamp);
    while (times.size() > 5)
        times.pop_front();
}
PresenceMode Application::presenceMode(const Buffer &b) const {
    return effectivePresenceMode(model.settings, b.id, b.target);
}
bool Application::presenceVisible(const Buffer &b, const Event &e) const {
    if (e.own && e.type == "join")
        return false;
    if (flag(e, "force-presence"))
        return true;
    auto net = model.networks.find(b.server);
    if (e.own ||
        (net != model.networks.end() && fold(b.server, e.nick) == fold(b.server, net->second.nick)))
        return true;
    const auto mode = presenceMode(b);
    if (mode == PresenceMode::All)
        return true;
    if (mode == PresenceMode::Hidden)
        return false;
    auto i = activity_.find(b.id + "\n" + fold(b.server, e.nick));
    if (i == activity_.end() || i->second.empty())
        return false;
    const auto at = e.timestamp > 0 ? e.timestamp : epoch();
    int count = 0;
    for (auto time : i->second) {
        if (time <= at && at - time <= 300)
            return true;
        if (time <= at && at - time <= 7 * 86400)
            ++count;
    }
    return count >= 5;
}
void Application::presence(Buffer &b, Event e, const string &text, bool emit) {
    const bool eligible = presenceVisible(b, e);
    if (!eligible && presenceMode(b) != PresenceMode::Smart && !(e.own && e.type == "join"))
        return;
    Message m;
    m.id = e.id.empty() ? localId() : e.id;
    m.nick = e.nick;
    m.text = text;
    m.time = e.time;
    m.timestamp = e.timestamp > 0 ? e.timestamp : (e.history ? 0 : epoch());
    m.arrival = model.now;
    m.history = e.history;
    m.own = e.own;
    m.presence = true;
    if (e.type == "join")
        m.activity = ActivityKind::Join;
    else if (e.type == "part")
        m.activity = ActivityKind::Part;
    else if (e.type == "quit")
        m.activity = ActivityKind::Quit;
    else if (e.type == "nick") {
        m.activity = ActivityKind::Nick;
        m.activityTarget = e.text;
    }
    e.id = m.id;
    insert(b, std::move(m));
    if (emit && eligible)
        effect(std::move(e), b);
}
bool Application::insert(Buffer &b, Message m, bool persist, const string &completedSend,
                         bool confirmed, bool *firstAdmission) {
    if (firstAdmission)
        *firstAdmission = false;
    ++mentionsLiveRevision_;
    if (!m.id.empty()) {
        auto duplicate = std::find_if(b.messages.begin(), b.messages.end(),
                                      [&](const auto &old) { return old.id == m.id; });
        if (duplicate != b.messages.end()) {
            captureHistoryRow(b, *duplicate);
            return false;
        }
    }
    if (m.history && m.timestamp > 0) {
        const auto duplicate =
            std::find_if(b.messages.begin(), b.messages.end(), [&](const auto &old) {
                return !old.pending && old.timestamp == m.timestamp && old.time == m.time &&
                       fold(b.server, old.nick) == fold(b.server, m.nick) && old.text == m.text &&
                       (!m.own || (old.own && old.reply == m.reply)) && old.action == m.action &&
                       old.presence == m.presence && old.activity == m.activity &&
                       (old.id.starts_with("local:") || m.id.empty() || m.id.starts_with("local:"));
            });
        if (duplicate != b.messages.end()) {
            captureHistoryRow(b, *duplicate);
            return false;
        }
    }
    bool admissionKnown = true;
    bool anonymousReplay = false;
    if (m.history && m.id.empty() && savingAllowed_ && persist && completedSend.empty() &&
        (b.kind == "channel" || b.kind == "query")) {
        try {
            if (auto old = storage_.historyReplay(b.id, m);
                old && std::none_of(b.messages.begin(), b.messages.end(),
                                    [&](const auto &row) { return row.id == old->id; })) {
                m = std::move(*old);
                anonymousReplay = true;
                if (applyingHistory_)
                    historyCanonicalId_ = m.id;
            }
        } catch (const std::exception &e) {
            if (applyingHistory_)
                throw;
            admissionKnown = false;
            report(e.what(), b.server);
        }
    }
    if (m.id.empty())
        m.id = localId();
    bool durableReplay = anonymousReplay;
    if (!anonymousReplay && savingAllowed_ && persist && !m.id.starts_with("local:")) {
        try {
            if (auto old = storage_.message(b.id, m.id)) {
                durableReplay = true;
                m.mention = m.mention || old->mention;
                if (m.mentionNick.empty())
                    m.mentionNick = old->mentionNick;
                m.storageSequence = old->storageSequence;
                m.orderingTimestamp = old->orderingTimestamp;
                m.historyOrder = old->historyOrder;
                if (m.previewOrigin != PreviewOrigin::Chat)
                    m.previewOrigin = old->previewOrigin;
                m.reactions = old->reactions;
                if (old->deleted) {
                    m.deleted = true;
                    m.text.clear();
                    m.reactions.clear();
                }
            }
        } catch (const std::exception &e) {
            if (applyingHistory_)
                throw;
            admissionKnown = false;
            report(e.what(), b.server);
        }
    }
    if (auto source = unsavedSources_.find(b.id); source != unsavedSources_.end())
        for (const auto &row : source->second.messages)
            if (row.id == m.id) {
                admissionKnown = false;
                if (!row.deleted)
                    continue;
                m.deleted = true;
                m.text.clear();
                m.reactions.clear();
                break;
            }
    if (firstAdmission)
        *firstAdmission = admissionKnown && !durableReplay && !m.deleted;
    if (!admissionKnown || durableReplay || m.deleted)
        m.liveChat = false;
    if (m.orderingTimestamp <= 0)
        m.orderingTimestamp = m.timestamp;
    const bool stored = anonymousReplay || !persist || store(b, m, false, completedSend, confirmed);
    if (persist && m.history && !m.presence && !m.deleted && !durableReplay && stored &&
        m.storageSequence > 0 && (b.kind == "channel" || b.kind == "query"))
        b.chatReplaySequences.insert(m.storageSequence);
    if (!m.history && !durableReplay)
        recordChatActivity(b, m);
    if (!anonymousReplay)
        activity(b, m);
    bool appendOnly = true;
    const auto incomingTime = irc::parseTimestampParts(m.time);
    const bool incomingKnown =
        incomingTime || ((m.history || m.timestampFromHistory) && m.timestamp > 0);
    const auto knownForInsertion = [&](const Message &existing) {
        return chronologyKnown(existing) ||
               (m.history && incomingTime && existing.own && existing.timestamp > 0 &&
                existing.label.starts_with(outboxLabelPrefix));
    };
    auto earlierThan = [&](const Message &existing) {
        if (existing.history && existing.timestamp == 0)
            return false;
        if (m.history && m.timestamp == 0)
            return !(existing.history && existing.timestamp == 0);
        if (!incomingKnown || !knownForInsertion(existing))
            return false;
        if (chronologyLess(m, existing))
            return true;
        if (chronologyLess(existing, m))
            return false;
        return m.history && incomingTime && irc::parseTimestampParts(existing.time) &&
               m.historyOrder >= 0 && existing.historyOrder >= 0 && historyTieLess(m, existing);
    };
    auto lastTimed = b.messages.rbegin();
    if (incomingKnown && !(m.history && m.timestamp == 0))
        while (lastTimed != b.messages.rend() && !knownForInsertion(*lastTimed) &&
               !(lastTimed->history && lastTimed->timestamp == 0))
            ++lastTimed;
    if (lastTimed == b.messages.rend() || !earlierThan(*lastTimed))
        b.messages.push_back(std::move(m));
    else {
        auto pos = std::find_if(b.messages.begin(), b.messages.end(), earlierThan);
        appendOnly = false;
        b.messages.insert(pos, std::move(m));
    }
    if (b.kind == "search") {
        const auto limit = static_cast<size_t>(std::clamp(model.settings.maxMessages, 1, 2000));
        if (b.messages.size() > limit)
            appendOnly = false;
        while (b.messages.size() > limit)
            b.messages.pop_front();
    } else
        ++messageCount_;
    if (!appendOnly)
        reviseMessages(b);
    recount(b);
    return stored;
}
std::optional<Application::ReadPosition> Application::readPosition(const Buffer &b) {
    if (b.readMarker.empty())
        return {};
    if (auto loaded = loadedMessageReadPosition(b, b.readMarker))
        return loaded;
    if (savingAllowed_)
        if (const auto stored = storage_.readPosition(b.id, b.readMarker))
            return ReadPosition{*stored, lastReadIndex};
    return {};
}
int Application::unreadAfter(const Buffer &b, const std::optional<ReadPosition> &position) const {
    int unread = 0;
    for (size_t i = 0; i < b.messages.size(); ++i) {
        const auto &m = b.messages[i];
        if ((!position || afterMessageReadPosition(m, i, *position)) &&
            countsMessageUnread(model, b, m))
            ++unread;
    }
    return unread;
}
void Application::recount(Buffer &b) {
    const bool readOnly = b.kind == "search" || b.kind == "summary";
    const auto position = readOnly ? std::nullopt : readPosition(b);
    b.readKey = position ? std::optional(position->first) : std::nullopt;
    b.unread = readOnly ? 0 : unreadAfter(b, position);
}
void Application::receive(Event e, bool previewCatchup) {
    auto &network = model.networks[e.server];
    e.own =
        e.own || (!network.nick.empty() && fold(e.server, e.nick) == fold(e.server, network.nick));
    if (!e.history && (e.own || flag(e, "pending")) && failedSubmission(e.label))
        return;
    if (flag(e, "search")) {
        const auto request = searchRequests_.find(e.server);
        if (flag(e, "pending") || request == searchRequests_.end() ||
            request->second.label != historyOwner(e) ||
            request->second.session != network.sessionGeneration)
            return;
        const auto *source = findBuffer(request->second.source);
        const string target =
            fold(e.server, e.target) == fold(e.server, network.nick) && !e.own && !e.nick.empty()
                ? e.nick
                : e.target;
        if (!source || source->server != e.server || source->target != request->second.target ||
            fold(e.server, target) != fold(e.server, source->target) ||
            !sourceBodyVisible(model, *source, e.nick, e.own))
            return;
        auto &results = buffer(e.server, "*search*", "search");
        Message m;
        m.id = e.id.empty() ? localId() : "search:" + fold(e.server, e.target) + ":" + e.id;
        m.nick = std::move(e.nick);
        m.text = std::move(e.text);
        m.time = std::move(e.time);
        m.timestamp = e.timestamp;
        m.sourceBuffer = source->id;
        m.sourceId = e.id;
        m.sourceServer = source->server;
        m.sourceTarget = source->target;
        m.reply = std::move(e.reply);
        m.action = e.type == "action";
        m.own = e.own;
        m.arrival = model.now;
        m.history = true;
        insert(results, std::move(m), false);
        return;
    }
    if (e.history)
        if (const auto owner = e.tags.find("history-owner");
            owner != e.tags.end() && e.label == owner->second)
            e.label.clear();
    auto routedQueue =
        flag(e, "pending") ? queuedSends_.find(tag(e, "submission")) : queuedSends_.end();
    if (routedQueue == queuedSends_.end() && e.own && !e.history && !e.label.empty())
        routedQueue = std::find_if(queuedSends_.begin(), queuedSends_.end(), [&](const auto &item) {
            return submissionPart(e.label, item.first);
        });
    if (routedQueue != queuedSends_.end())
        if (const auto *routed = findBuffer(routedQueue->second.buffer);
            routed && routed->server == e.server)
            e.target = routed->target;
    if (!e.history && !e.label.empty())
        for (const auto &[key, p] : pending_)
            if (p.label == e.label) {
                if (auto routed = findBuffer(p.buffer))
                    e.target = routed->target;
                break;
            }
    if (e.target.empty() || e.target == "*")
        e.target = "*server*";
    if (e.type == "notice" && e.nick.find('.') != string::npos && !channel(e.server, e.target))
        e.target = "*server*";
    if (fold(e.server, e.target) == fold(e.server, network.nick) && !e.own && !e.nick.empty())
        e.target = e.nick;
    const bool foolish = !e.own && isFool(model, e.server, e.nick);
    auto &b = buffer(e.server, e.target, e.target == "*server*" ? "server" : "", foolish);
    const bool pending = flag(e, "pending");
    const auto reaction =
        pending || e.reply.empty() ? irc::ReactionTag{} : irc::reactionTag(e.tags);
    const auto applyAnnotation = [&] {
        Event annotation;
        annotation.type = "reaction";
        annotation.server = e.server;
        annotation.target = b.target;
        annotation.nick = e.nick;
        annotation.id = e.reply;
        annotation.text = reaction.text;
        annotation.time = e.time;
        annotation.timestamp = e.timestamp;
        annotation.own = e.own;
        annotation.history = e.history;
        if (const auto id = e.tags.find("msgid"); id != e.tags.end())
            annotation.tags["msgid"] = id->second;
        if (reaction.removing)
            annotation.tags["remove"] = "1";
        // The text row, not its reaction target, anchors this wire event in history.
        auto canonical = std::move(historyCanonicalId_);
        reduce(annotation);
        historyCanonicalId_ = std::move(canonical);
    };
    const string submission = pending ? tag(e, "submission") : string{};
    if (submission.starts_with(outboxLabelPrefix)) {
        outboxGhost(b, e, submission);
        return;
    }
    auto queued = pending ? queuedSends_.find(submission) : queuedSends_.end();
    auto retry =
        pending && !e.label.empty()
            ? std::find_if(b.messages.begin(), b.messages.end(),
                           [&](const auto &m) {
                               return m.own && m.id.starts_with("local:") && m.label == e.label;
                           })
            : b.messages.end();
    if (retry != b.messages.end() && queued == queuedSends_.end() && !submission.empty() &&
        e.label == submission && !flag(e, "submission-complete")) {
        // The server's existing multiline fallback is about to replace the full original.
        const string actionText = retry->action ? "/me " + retry->text : string{};
        const auto pendingOriginal = pending_.find(b.id + "\n" + retry->id);
        const auto *raw = pendingOriginal != pending_.end() && pendingOriginal->second.originalText
                              ? &*pendingOriginal->second.originalText
                              : nullptr;
        const string &original = raw ? *raw : retry->action ? actionText : retry->text;
        queued = queuedSends_.emplace(submission, QueuedSend{b.id, original, ++sequence_}).first;
        queued->second.preserveRaw = raw != nullptr;
        try {
            if (savingAllowed_)
                storage_.queueSend(b, submission, original);
        } catch (const std::exception &error) {
            Event failed;
            failed.server = b.server;
            failed.label = submission;
            recoverQueuedSends(failed, error.what());
            report(error.what(), b.server);
            return;
        }
    }
    const bool complete = queued != queuedSends_.end() && flag(e, "submission-complete");
    if (queued != queuedSends_.end()) {
        queued->second.complete = complete;
        if (complete) {
            const auto count = tag(e, "submission-parts");
            const auto parsed =
                std::from_chars(count.data(), count.data() + count.size(), queued->second.parts);
            if (parsed.ec != std::errc{} || parsed.ptr != count.data() + count.size())
                queued->second.parts = 0;
        }
    }
    string completedSend =
        complete && queued->second.stored && queued->second.parts && !queued->second.preserveRaw
            ? queued->first
            : string{};
    if (retry != b.messages.end()) {
        retry->text = e.text;
        retry->nick = e.nick;
        retry->pending = true;
        if (retry->sendStatus != SendStatus::Confirmed)
            retry->sendStatus = SendStatus::Queued;
        retry->action = e.type == "action";
        retry->reply = e.reply;
        ++b.messagesContentRevision;
        pending_[b.id + "\n" + retry->id] = {b.id, retry->id, model.now, e.label};
        if (const auto raw = e.tags.find("original-text"); raw != e.tags.end())
            pending_.at(b.id + "\n" + retry->id).originalText = raw->second;
        const bool stored = store(b, *retry, true, completedSend);
        if (queued != queuedSends_.end()) {
            queued->second.stored &= stored;
            if (stored && !completedSend.empty())
                queuedSends_.erase(queued);
        }
        return;
    }
    if (pending)
        e.id = localId();
    if (e.own && !pending) {
        auto old = std::find_if(b.messages.begin(), b.messages.end(), [&](const auto &m) {
            const bool waiting = pending_.contains(b.id + "\n" + m.id);
            if (!m.own)
                return false;
            const bool sameId = !e.id.empty() && e.id == m.id;
            if (!waiting && !(m.id.starts_with("local:") && !m.label.empty()) && !sameId)
                return false;
            return (!e.label.empty() && e.label == m.label) || sameId ||
                   (!e.history && waiting && e.label.empty() && e.text == m.text &&
                    (e.type == "action") == m.action && model.now - m.arrival <= 30);
        });
        if (old != b.messages.end()) {
            if (applyingHistory_ && old->storageSequence <= 0 && !old->history)
                historyCanonicalExisting_ = true;
            const bool wasRead = b.readMarker == old->id || b.readMarker == "local:" + old->id;
            const bool correctedActivity =
                old->id == b.lastChatId || old->pending || b.replayChatKeys.contains(old->id);
            const string previousId = old->id;
            auto replayKey = b.replayChatKeys.extract(previousId);
            const bool previouslyEligible =
                (b.kind == "channel" || b.kind == "query") &&
                (!old->history || (old->storageSequence > 0 &&
                                   !b.chatReplaySequences.contains(old->storageSequence)));
            if (e.history && (!replayKey.empty() || previouslyEligible)) {
                if (replayKey.empty()) {
                    const auto timestamp =
                        old->orderingTimestamp > 0 ? old->orderingTimestamp : old->timestamp;
                    b.replayChatKeys.emplace(
                        previousId, ChatActivityKey{timestamp, old->storageSequence, old->time});
                    replayKey = b.replayChatKeys.extract(previousId);
                }
                replayKey.key() = e.id.empty() ? previousId : e.id;
                b.replayChatKeys.insert(std::move(replayKey));
            }
            pending_.erase(b.id + "\n" + old->id);
            const bool idChanged = !e.id.empty() && old->id != e.id;
            // A labeled confirmation can admit the wire body even without a msgid.
            bool firstAdmission = !reaction.text.empty() && (idChanged || !e.label.empty()) &&
                                  previousId.starts_with("local:") && !old->deleted &&
                                  old->sendStatus != SendStatus::Confirmed;
            if (firstAdmission && idChanged) {
                firstAdmission = std::none_of(b.messages.begin(), b.messages.end(),
                                              [&](const auto &row) { return row.id == e.id; });
                if (firstAdmission && savingAllowed_)
                    try {
                        firstAdmission = !storage_.message(b.id, e.id).has_value();
                    } catch (const std::exception &error) {
                        if (applyingHistory_)
                            throw;
                        firstAdmission = false;
                        report(error.what(), b.server);
                    }
            }
            const auto previousTimestamp = old->timestamp;
            const auto previousOrdering = orderingTime(*old);
            const auto previousFraction = markerFraction(old->time);
            const bool previouslyKnown = chronologyKnown(*old);
            const bool timeChanged = !e.time.empty() && old->time != e.time;
            const bool labelChanged = !e.history && !e.label.empty() && old->label != e.label;
            if (idChanged || labelChanged)
                reviseMessages(b);
            if (idChanged)
                old->id = e.id;
            if (labelChanged)
                old->label = e.label;
            old->pending = false;
            old->sendStatus = SendStatus::Confirmed;
            if (e.timestamp > 0) {
                old->timestamp = e.timestamp;
                old->orderingTimestamp = e.timestamp;
                old->timestampFromHistory = e.history;
            }
            if (!e.time.empty())
                old->time = e.time;
            old->text = e.text;
            old->reply = e.reply.empty() ? old->reply : e.reply;
            if (wasRead)
                b.readMarker = old->time.empty() ? "local:" + old->id : old->time;
            const string completed = confirmQueuedSend(b, old->label);
            const bool stored = store(b, *old, true, completed, true);
            if (e.history && old->storageSequence > 0)
                b.chatReplaySequences.insert(old->storageSequence);
            if (e.history && b.lastChatId == previousId)
                b.lastChatId = old->id;
            if (!e.history)
                b.chatReplaySequences.erase(old->storageSequence);
            if (!e.history && (idChanged || correctedActivity))
                repairChatActivity(b);
            if (stored && !completed.empty())
                queuedSends_.erase(completed);
            if (wasRead) {
                if (savingAllowed_)
                    try {
                        storage_.read(b.id, b.readMarker);
                    } catch (const std::exception &error) {
                        if (applyingHistory_)
                            throw;
                        report(error.what(), b.server);
                    }
                if (!applyingHistory_ && markerTime(b.readMarker) > 0)
                    if (auto c = client(b.server))
                        c->markRead(b.target, b.readMarker);
            }
            if (chronologyKnown(*old) &&
                (previousTimestamp != old->timestamp || previousOrdering != orderingTime(*old) ||
                 timeChanged || !previouslyKnown)) {
                const bool durableCohortEntry = previouslyKnown && stored &&
                                                old->storageSequence > 0 &&
                                                old->historyOrder >= 0 &&
                                                (previousOrdering != orderingTime(*old) ||
                                                 previousFraction != markerFraction(old->time));
                auto confirmationLess = [&](const Message &a, const Message &other) {
                    if (chronologyLess(a, other))
                        return true;
                    return durableCohortEntry && !chronologyLess(other, a) &&
                           a.storageSequence > 0 && other.storageSequence > 0 &&
                           a.historyOrder >= 0 && other.historyOrder >= 0 &&
                           historyTieLess(a, other);
                };
                auto destination = old;
                auto candidate = old;
                while (candidate != b.messages.begin()) {
                    --candidate;
                    if (candidate->history && candidate->timestamp == 0)
                        break;
                    if (!chronologyKnown(*candidate))
                        continue;
                    if (!confirmationLess(*old, *candidate))
                        break;
                    destination = candidate;
                }
                if (destination != old)
                    std::rotate(destination, old, std::next(old));
                else {
                    destination = std::next(old);
                    for (candidate = destination; candidate != b.messages.end(); ++candidate) {
                        if (!chronologyKnown(*candidate))
                            continue;
                        if (!confirmationLess(*candidate, *old))
                            break;
                        destination = std::next(candidate);
                    }
                    if (destination != std::next(old))
                        std::rotate(old, std::next(old), destination);
                }
                reviseMessages(b);
            }
            recount(b);
            if (firstAdmission)
                applyAnnotation();
            return;
        }
        completedSend = confirmQueuedSend(b, e.label);
    }
    const bool previewChat = b.kind == "channel" && !e.own && !pending && !foolish &&
                             (!e.history || previewCatchup) && tag(e, "command") != "NOTICE" &&
                             (e.type == "message" || e.type == "action");
    if (!e.id.empty()) {
        auto existing = std::find_if(b.messages.begin(), b.messages.end(),
                                     [&](const auto &message) { return message.id == e.id; });
        if (existing != b.messages.end()) {
            if (existing->previewOrigin == PreviewOrigin::Legacy && !existing->deleted &&
                existing->text == e.text && existing->nick == e.nick &&
                existing->reply == e.reply && existing->action == (e.type == "action") &&
                (previewChat || e.type == "notice" || tag(e, "command") == "NOTICE")) {
                existing->previewOrigin =
                    previewChat ? PreviewOrigin::Chat : PreviewOrigin::Excluded;
                store(b, *existing, true);
            }
            captureHistoryRow(b, *existing);
            return;
        }
    }
    const auto notificationLevel = effectiveNotificationLevel(model.settings, b);
    bool restoreArchive = b.archived && notificationLevel != NotificationLevel::Muted &&
                          !e.history && !e.own && !foolish &&
                          (b.kind == "channel" || b.kind == "query");
    if (restoreArchive && savingAllowed_ && !e.id.empty())
        try {
            restoreArchive = !storage_.message(b.id, e.id).has_value();
        } catch (const std::exception &error) {
            report(error.what(), b.server);
            restoreArchive = false;
        }
    if (restoreArchive)
        b.archived = false;
    Message m;
    m.id = e.id.empty() && !e.history ? localId() : e.id;
    m.nick = e.nick;
    m.text = e.text;
    m.time = e.time;
    m.reply = e.reply;
    m.label = e.label;
    m.timestamp = e.timestamp > 0 ? e.timestamp : (e.history ? 0 : epoch());
    m.arrival = model.now;
    m.own = e.own;
    m.history = e.history;
    m.pending = pending;
    m.sendStatus = !m.own ? SendStatus::None : pending ? SendStatus::Queued : SendStatus::Confirmed;
    m.action = e.type == "action";
    if (previewChat)
        m.previewOrigin = PreviewOrigin::Chat;
    m.liveChat = !m.own && !m.history && !pending && !foolish &&
                 (e.type == "message" || m.action) && (b.kind == "channel" || b.kind == "query");
    if (pending && m.own && !m.history && queued != queuedSends_.end() &&
        queued->second.buffer == b.id && !queued->second.recovered)
        m.handoff = std::exchange(queued->second.handoff, std::nullopt);
    if (!m.own && b.kind != "server") {
        m.mention = actualNickMention(m.text, network.nick, network.caseMapping);
        if (m.mention)
            m.mentionNick = network.nick;
        if (!m.mention)
            for (const auto &rule : model.settings.notifications.rules) {
                if ((!rule.network.empty() && rule.network != b.server) ||
                    (!rule.target.empty() && (rule.network.empty() ||
                                              fold(b.server, rule.target) != fold(b.server, b.target))))
                    continue;
                if (!actualNickMention(m.text, rule.phrase, network.caseMapping))
                    continue;
                const bool excluded = std::ranges::any_of(
                    rule.exception | std::views::split(','), [&](const auto &part) {
                        auto phrase = std::string_view(part.begin(), part.end());
                        const auto start = phrase.find_first_not_of(" \t");
                        if (start == std::string_view::npos)
                            return false;
                        phrase = phrase.substr(start, phrase.find_last_not_of(" \t") - start + 1);
                        return actualNickMention(m.text, phrase, network.caseMapping);
                    });
                if (!excluded) {
                    m.mention = true;
                    break;
                }
            }
        if (!m.mention && !m.reply.empty() && m.reply != e.id &&
            !m.reply.starts_with("local:") && !m.reply.starts_with("local-")) {
            const auto original = std::ranges::find(b.messages, m.reply, &Message::id);
            if (original != b.messages.end())
                m.mention = original->own && !original->deleted && !original->presence &&
                            !original->pending;
            else if (savingAllowed_)
                try {
                    m.mention = storage_.ownReplyTarget(b.id, m.reply);
                } catch (const std::exception &error) {
                    if (applyingHistory_)
                        throw;
                    report(error.what(), b.server);
                }
        }
    }
    const string id = m.id;
    const bool mention = m.mention;
    const auto previousUnread = b.unread;
    if (pending)
        pending_[b.id + "\n" + id] = {b.id, id, model.now, e.label};
    if (pending)
        if (const auto raw = e.tags.find("original-text"); raw != e.tags.end())
            pending_.at(b.id + "\n" + id).originalText = raw->second;
    bool firstAdmission = false;
    const bool stored = insert(b, std::move(m), true, completedSend, e.own && !pending,
                               &firstAdmission);
    if (queued != queuedSends_.end()) {
        queued->second.stored &= stored;
        if (stored && !completedSend.empty())
            queuedSends_.erase(queued);
    } else if (stored && !completedSend.empty())
        queuedSends_.erase(completedSend);
    if (restoreArchive)
        save();
    std::erase_if(b.typing, [&](const auto &item) {
        return fold(e.server, item.first) == fold(e.server, e.nick);
    });
    if (!e.history && !b.messages.empty()) {
        const auto &last = b.messages.back();
        if (last.id == id ? last.deleted
                          : std::any_of(b.messages.begin(), b.messages.end(), [&](const auto &row) {
                                return row.id == id && row.deleted;
                            }))
            return;
    }
    if (!firstAdmission)
        return;
    e.id = id;
    if (pending)
        e.type = "send";
    else if (mention && !foolish)
        e.type = "mention";
    if (!pending || submission.empty() || e.label == submission)
        effect(e, b);
    const bool chat = (b.kind == "channel" || b.kind == "query") &&
                      (e.type == "message" || e.type == "action" || mention);
    if (chat && !foolish && !e.history && !e.own &&
        permitsNotification(notificationLevel, mention, b.kind == "query")) {
        auto notification = e;
        notification.type = "notify";
        notification.sourceBuffer = b.id;
        notification.highlight = mention;
        model.effects.push_back(std::move(notification));
    }
    if (!b.archived && (notificationLevel != NotificationLevel::Muted || mention) && !foolish &&
        !e.history && b.unread > previousUnread && !visible(b)) {
        model.status = activityStatusPrefix + b.target;
        activityStatusBuffer_ = b.id;
    }
    if (!reaction.text.empty())
        applyAnnotation();
}
void Application::groupPresence(Event e, bool joins, bool explicitBatch) {
    auto &b = buffer(e.server, e.target);
    if (joins && e.own) {
        presence(b, e, e.nick + " joined " + b.target, false);
        return;
    }
    if (applyingHistory_ && presenceMode(b) == PresenceMode::Hidden) {
        // Complete pages can write hidden evidence immediately, retaining its canonical identity.
        presence(b, e, e.nick + (joins ? " joined " : " quit: ") + (joins ? b.target : e.text),
                 false);
        return;
    }
    const string key = e.server + "\n" + (joins ? "join\n" : "quit\n") +
                       (tag(e, "batch").empty() ? e.text : tag(e, "batch"));
    auto expired = presenceGroups_.find(key);
    if (expired != presenceGroups_.end() && model.now - expired->second.started >= 10) {
        if (!expired->second.emitted)
            flushPresence(expired->second, false);
        presenceGroups_.erase(expired);
    }
    auto [it, created] = presenceGroups_.try_emplace(key);
    auto &group = it->second;
    if (created) {
        group.started = model.now;
        group.joins = joins;
    }
    group.explicitBatch = group.explicitBatch || explicitBatch;
    if (presenceMode(b) != PresenceMode::Hidden) {
        if (e.id.empty())
            e.id = localId();
        presence(b, e, e.nick + (joins ? " joined " : " quit: ") + (joins ? b.target : e.text),
                 false);
    }
    group.events.push_back(std::move(e));
    set<string> nicks;
    for (const auto &event : group.events)
        nicks.insert(fold(event.server, event.nick));
    if (group.explicitBatch || nicks.size() >= 3)
        flushPresence(group, true);
}
void Application::flushPresence(PresenceGroup &group, bool aggregate) {
    if (group.emitted)
        return;
    for (const auto &e : group.events) {
        auto &b = buffer(e.server, e.target);
        if (!e.own && isFool(model, b.server, e.nick))
            continue;
        if (aggregate) {
            if (presenceMode(b) == PresenceMode::Hidden || e.history || !visible(b))
                continue;
            auto event = e;
            event.type = group.joins ? "join" : "netsplit";
            effect(event, b);
            break;
        }
        if (presenceMode(b) == PresenceMode::Hidden)
            presence(b, e,
                     e.nick + (group.joins ? " joined " : " quit: ") +
                         (group.joins ? b.target : e.text));
        else if (presenceVisible(b, e))
            effect(e, b);
    }
    group.emitted = true;
}

void Application::reduce(const Event &input, bool previewCatchup) {
    if (sojuRetired_.contains(input.server))
        return;
    if (historyMutation(input) && flag(input, "search"))
        return;
    if (!applyingHistory_ && historyEvent(input))
        return;
    if (input.history && input.type != "message" && input.type != "notice" &&
        input.type != "action" && !historyMutation(input) && input.type != "history_begin" &&
        input.type != "history_end" && input.type != "history_target")
        return;
    Event e = input;
    const bool routedCommand = commandResponse(e);
    if (e.type == "network" && tag(e, "kind") == "command-complete")
        return;
    auto &n = model.networks[e.server];
    n.name = e.server;
    if (e.type == "dcc-file") {
        dccEvent(e);
        return;
    }
    if (e.type == "connection-retry") {
        if (n.state == "Disconnected")
            n.retrying = true;
        return;
    }
    if (e.type == "outbox-not-sent") {
        outboxNotSent(e);
        return;
    }
    if (e.type == "sent") {
        if (e.label.empty() || failedLabels_.contains(e.label) || failedSubmission(e.label))
            return;
        const bool noEcho = tag(e, "echo-expected") == "0";
        // Labels include the originating client/submission session. Never match text
        // or visual pending state: either can also describe a different send.
        for (auto &[id, b] : model.buffers)
            if (b.server == e.server)
                for (auto &m : b.messages)
                    if (m.own && m.label == e.label && m.sendStatus == SendStatus::Queued) {
                        m.sendStatus = SendStatus::Sent;
                        ++b.messagesContentRevision;
                        if (noEcho && m.label.starts_with(outboxLabelPrefix)) {
                            m.pending = false;
                            pending_.erase(id + "\n" + m.id);
                            store(b, m, true);
                        }
                    }
        if (noEcho)
            for (auto queued = queuedSends_.begin(); queued != queuedSends_.end(); ++queued) {
                auto &send = queued->second;
                if (!send.preserveRaw || !submissionPart(e.label, queued->first))
                    continue;
                send.written.insert(e.label);
                if (!send.complete || !send.parts || send.written.size() != send.parts)
                    break;
                auto *chat = findBuffer(send.buffer);
                if (!chat)
                    break;
                bool stored = true;
                for (auto &message : chat->messages)
                    if (message.own && submissionPart(message.label, queued->first)) {
                        message.pending = false;
                        stored &= store(*chat, message, true);
                    }
                if (stored) {
                    if (savingAllowed_)
                        storage_.recoverSend(*chat, queued->first);
                    queuedSends_.erase(queued);
                }
                break;
            }
        return;
    }
    if (!historyOwner(e).empty() && retiredSearchHistory_.contains(historyOwner(e)))
        return;
    if (e.history && searchJump_ && historyOwner(e) == searchJump_->label) {
        auto &jump = *searchJump_;
        if (e.server != jump.server || !findBuffer(jump.sourceBuffer) ||
            n.sessionGeneration != jump.session)
            return;
        const auto *source = findBuffer(jump.sourceBuffer);
        const string eventTarget =
            fold(e.server, e.target) == fold(e.server, n.nick) && !e.own && !e.nick.empty()
                ? e.nick
                : e.target;
        if (!source || source->server != jump.server || source->target != jump.target ||
            fold(e.server, eventTarget) != fold(e.server, jump.target))
            return;
        const auto &row = jump.row;
        if ((e.type == "message" || e.type == "action" || e.type == "notice") &&
            (row.sourceId.empty() || row.sourceId == e.id) && e.nick == row.nick &&
            e.text == row.text && e.reply == row.reply && (e.type == "action") == row.action &&
            e.time == row.time) {
            if (e.id.empty())
                e.id = localId();
            jump.matchedId = e.id;
            ++jump.matches;
        }
    }
    if ((e.history || e.type == "history_begin" || e.type == "history_end") && !flag(e, "search") &&
        !historyOwner(e).empty()) {
        auto route = activeHistory_.find(historyOwner(e));
        if (route != activeHistory_.end())
            if (auto b = findBuffer(route->second))
                e.target = b->target;
    }
    if (e.type == "message" || e.type == "action" || e.type == "notice") {
        receive(std::move(e), previewCatchup);
        return;
    }
    if (e.type == "state") {
        const string old = n.state;
        n.state = e.text;
        n.dccLocalAddress = n.state == "Ready" ? tag(e, "dcc-local-address") : string{};
        n.error = tag(e, "error");
        n.certificateChallenge.reset();
        if (n.state == "Failed" && e.tags.contains("tls-sha256")) {
            const auto port = tag(e, "tls-port");
            TlsCertificate certificate{tag(e, "tls-host"), 0, tag(e, "tls-sha256")};
            const auto [end, error] =
                std::from_chars(port.data(), port.data() + port.size(), certificate.port);
            if (error == std::errc{} && end == port.data() + port.size() && certificate.port > 0 &&
                certificate.port <= 65535 && !certificate.host.empty())
                n.certificateChallenge = std::move(certificate);
        }
        n.retrying = false;
        if (n.state != "Ready" && !n.firstChannel.empty()) {
            n.firstChannelError = "Connection ended before joining " + n.firstChannel + ".";
            n.firstChannel.clear();
        }
        if (!e.nick.empty())
            n.nick = e.nick;
        if (!tag(e, "nick").empty())
            n.nick = tag(e, "nick");
        if (e.text == "Connecting" || e.text == "Disconnected" || e.text == "Failed") {
            invalidateDcc(e.server);
            away_.erase(e.server);
            watchedPeers_.erase(e.server);
            sentProfiles_.erase(e.server);
            if (model.whoisProfile.server == e.server)
                clearWhoisMetadata();
            for (auto &[id, b] : model.buffers)
                if (b.server == e.server && b.kind == "query") {
                    b.peerPresence = PeerPresence::Unknown;
                    b.profileName.clear();
                }
            historyClassificationSettled_.erase(e.server);
            if (searchJump_ && searchJump_->server == e.server)
                cancelSearchJump();
            searchRequests_.erase(e.server);
            ++n.sessionGeneration;
            ++n.transportGeneration;
            n.prefixModes = "(ov)@+";
            n.channelModeTypes = "b,k,l,imnpst";
            n.banExceptionMode = 'e';
            n.inviteExceptionMode = 'I';
            invalidateChannelDirectory(e.server);
            if (model.whoisProfile.server == e.server)
                finishWhois("Connection changed before WHOIS completed");
            if (model.channelTools.server == e.server)
                invalidateChannelTools("Connection changed");
            std::erase_if(commandOrigins_,
                          [&](const auto &item) { return item.second.server == e.server; });
            n.fileHost.clear();
            n.saslAuthenticated = false;
            n.sojuDiscoveryComplete = false;
            n.sojuMutationSucceeded = false;
            sojuCatalogSeen_.erase(e.server);
            sojuCatalogBatch_.erase(e.server);
            if (n.sojuMutationPending) {
                n.sojuMutationPending = false;
                n.sojuMutationError = "Connection changed before management acknowledgement";
            }
            sojuMutations_.erase(e.server);
            cancelHistorySession(e.server);
        }
        if (e.text == "Connecting") {
            n.automaticHistoryPaused = false;
            n.sojuNetworks.clear();
            n.caps.clear();
            n.clientTagDeny.clear();
            caseMapping_.erase(e.server);
            n.caseMapping = "rfc1459";
            channelTypes_.erase(e.server);
            n.channelTypes = "#&+!";
            n.prefixModes = "(ov)@+";
            n.channelModeTypes = "b,k,l,imnpst";
            historyReferences_.erase(e.server);
            for (auto &[id, b] : model.buffers)
                if (b.server == e.server) {
                    recount(b);
                    clearAvatar(b);
                }
        }
        if (!n.error.empty())
            report(n.error, e.server);
        if (e.text == "Disconnected" || e.text == "Failed") {
            auto failed = e;
            failed.tags["unconfirmed"] = "1";
            failSends(failed, e.text + (n.error.empty() ? "" : " — " + n.error));
            std::erase_if(requestedHistory_,
                          [&](const auto &id) { return id.starts_with(e.server + "/"); });
            std::erase_if(activeHistory_, [&](const auto &item) {
                return item.second.starts_with(e.server + "/");
            });
            std::erase_if(initialHistory_, [&](const auto &item) {
                return item.second.starts_with(e.server + "/");
            });
            for (auto &[id, b] : model.buffers)
                if (b.server == e.server) {
                    b.joined = false;
                    clearAvatar(b);
                    b.loading = false;
                    b.initialHistorySync = HistorySyncState::Idle;
                    b.typing.clear();
                    b.nicks.clear();
                }
            if (old != e.text && (old == "Ready" || old == "Registering")) {
                for (const auto &[id, b] : model.buffers)
                    if (b.server == e.server && visible(b)) {
                        effect(e, b);
                        break;
                    }
            }
        }
        if (e.text == "Ready" && old != "Ready") {
            peersDirty_ = true;
            const bool root =
                std::any_of(model.servers.begin(), model.servers.end(),
                            [&](const auto &s) { return s.name == e.server && s.sojuAccount; });
            if (root && !n.caps.contains("soju.im/bouncer-networks"))
                n.sojuMutationError = "Soju server does not support network discovery";
            synchronizeSoju(e.server);
            for (const auto &s : model.servers)
                if (s.name == e.server) {
                    auto targets = s.channels;
                    const auto active = findBuffer(model.activeBuffer);
                    if (active && active->server == e.server)
                        std::stable_partition(targets.begin(), targets.end(), [&](const auto &t) {
                            return fold(e.server, t) == fold(e.server, active->target);
                        });
                    for (const auto &target : targets)
                        if (auto c = client(e.server))
                            c->command("JOIN " + target);
                }
            for (auto &[id, b] : model.buffers)
                if (b.server == e.server &&
                    (b.kind == "query" || (b.kind == "channel" && b.joined)))
                    requestHistory(b, "", true);
            joinLinkedChannels(e.server, true);
            updateIdleAway(e.server);
        }
        auto &b = buffer(e.server, "*server*", "server");
        Message m;
        m.id = localId();
        m.nick = "BlastIRC";
        m.text = e.text;
        m.timestamp = epoch();
        m.arrival = model.now;
        m.presence = true;
        insert(b, std::move(m));
        return;
    }
    if (e.type == "caps") {
        const bool hadHistory = n.caps.contains("draft/chathistory") ||
                                n.caps.contains("chathistory") || zncPlayback(e.server);
        const bool hadRead =
            n.caps.contains("draft/read-marker") || n.caps.contains("soju.im/read");
        n.caps = set<string>(e.params.begin(), e.params.end());
        watchedPeers_.erase(e.server);
        sentProfiles_.erase(e.server);
        peersDirty_ = true;
        if (model.whoisProfile.server == e.server) {
            profileLookup_.clear();
            if (!n.caps.contains("batch") || !n.caps.contains("draft/metadata-2"))
                clearWhoisMetadata();
        }
        if (!n.caps.contains("batch") || !n.caps.contains("draft/metadata-2"))
            for (auto &[id, b] : model.buffers)
                if (b.server == e.server) {
                    b.profileName.clear();
                    clearAvatar(b);
                }
        const bool hasHistory = n.caps.contains("draft/chathistory") ||
                                n.caps.contains("chathistory") || zncPlayback(e.server);
        if (searchJump_ && searchJump_->server == e.server &&
            !n.caps.contains("draft/chathistory") && !n.caps.contains("chathistory")) {
            cancelSearchJump();
            report("Original message history is unavailable", e.server);
        }
        const bool hasRead =
            n.caps.contains("draft/read-marker") || n.caps.contains("soju.im/read");
        if (hadHistory && !hasHistory)
            cancelHistorySession(e.server);
        if (n.state == "Ready")
            for (auto &[id, b] : model.buffers)
                if (b.server == e.server && (b.joined || b.kind == "query")) {
                    if (!hadHistory && hasHistory)
                        requestHistory(b, "", true);
                    if (!hadRead && hasRead && markerTime(b.readMarker) > 0)
                        if (auto c = client(e.server))
                            c->markRead(b.target, b.readMarker);
                }
        return;
    }
    if (e.type == "error") {
        const string reason = e.text.empty() ? eventBody(e) : e.text;
        if (flag(e, "send-failed")) {
            const bool restored = failSends(e, reason);
            if (!restored && !e.target.empty())
                restoreDraft(buffer(e.server, e.target), tag(e, "original-text"), true);
        }
        if (!routedCommand)
            report(reason, e.server);
        return;
    }
    if (e.type == "network") {
        auto kind = tag(e, "kind");
        if (!e.nick.empty() && (kind == "chghost" || kind == "account" || kind == "setname"))
            invalidateDcc(e.server, e.nick);
        constexpr std::array joinErrors{"403", "405", "437", "471", "473", "474",
                                        "475", "476", "477", "479", "489"};
        const auto command = tag(e, "command");
        const bool standard =
            command == "FAIL" && e.params.size() >= 4 && e.params.front() == "JOIN";
        const size_t target = standard ? 2 : 1;
        if (e.params.size() > target &&
            (standard || std::ranges::find(joinErrors, command) != joinErrors.end())) {
            const auto room = fold(e.server, e.params[target]);
            if (!n.firstChannel.empty() && room == fold(e.server, n.firstChannel)) {
                n.firstChannelError = "Could not join " + n.firstChannel + ": " + e.text;
                n.firstChannel.clear();
            }
            for (auto &send : waitingSends_)
                if (const auto *b = findBuffer(send.buffer); b && b->server == e.server &&
                                                             b->kind == "channel" && !b->joined &&
                                                             room == fold(e.server, send.target))
                    send.deadline = model.now;
        }
        if (kind == "isupport-settled") {
            historyClassificationSettled_.insert(e.server);
            return;
        }
        if (kind == "authentication") {
            n.saslAuthenticated = flag(e, "authenticated") && tag(e, "mechanism") == "PLAIN";
            return;
        }
        if (kind == "peer-presence") {
            if (e.history || n.state != "Ready")
                return;
            const auto status = tag(e, "presence");
            const auto presence = status == "online" ? PeerPresence::Online
                                  : status == "away" ? PeerPresence::Away
                                  : status == "offline" ? PeerPresence::Offline
                                                        : PeerPresence::Unknown;
            const auto key = fold(e.server, e.target);
            if (auto *b = findBuffer(e.server + "/" + key); b && b->kind == "query") {
                b->peerPresence = presence;
                if (presence == PeerPresence::Offline) {
                    b->profileName.clear();
                    clearAvatar(*b);
                }
            }
            if (presence == PeerPresence::Offline && model.whoisProfile.server == e.server &&
                fold(e.server, model.whoisProfile.target) == key)
                clearWhoisMetadata();
            return;
        }
        if (kind == "metadata") {
            if (e.history || !n.caps.contains("batch") || !n.caps.contains("draft/metadata-2"))
                return;
            const auto command = upper(tag(e, "command"));
            const size_t offset = command == "761" || command == "766" ? 1 : 0;
            if ((command != "METADATA" && command != "761" && command != "766") ||
                e.params.size() < offset + (command == "766" ? 2 : 3))
                return;
            const auto &target = e.params[offset];
            const std::string_view key = e.params[offset + 1];
            const std::string_view value = command == "766" || e.params.size() == offset + 3
                                               ? std::string_view{}
                                               : e.params[offset + 3];
            if (!channel(e.server, target)) {
                if (!irc::validNickname(target) || !validProfileField(key, {}))
                    return;
                const auto field = validProfileField(key, value) ? value : std::string_view{};
                const auto peer = fold(e.server, target);
                auto setAvatar = [&](Buffer &b) {
                    if (b.avatar != field) {
                        clearAvatar(b);
                        b.avatar = field;
                    }
                };
                const auto b = findBuffer(e.server + "/" + peer);
                if (b && b->kind == "query" &&
                    (value.empty() || b->peerPresence != PeerPresence::Offline)) {
                    if (key == "avatar")
                        setAvatar(*b);
                    else if (key == "display-name")
                        b->profileName = field;
                }
                auto &profile = model.whoisProfile;
                if (profile.open && profile.server == e.server &&
                    profile.sessionGeneration == n.sessionGeneration &&
                    fold(e.server, profile.target) == peer &&
                    (value.empty() || !b || b->peerPresence != PeerPresence::Offline)) {
                    if (key == "avatar") {
                        whoisAvatar_.id = "\x01whois-avatar";
                        whoisAvatar_.kind = "query";
                        whoisAvatar_.server = e.server;
                        whoisAvatar_.target = target;
                        setAvatar(whoisAvatar_);
                    } else if (field.empty())
                        profile.metadata.erase(string(key));
                    else
                        profile.metadata[string(key)] = field;
                    ++profile.revision;
                }
                return;
            }
            if (key != "avatar")
                return;
            auto room =
                std::find_if(model.buffers.begin(), model.buffers.end(), [&](const auto &entry) {
                    const auto &b = entry.second;
                    return b.server == e.server && b.kind == "channel" && b.joined &&
                           fold(e.server, b.target) == fold(e.server, target);
                });
            if (room == model.buffers.end())
                return;
            auto &b = room->second;
            if (b.avatar != value) {
                clearAvatar(b);
                if (value.size() <= 2048)
                    b.avatar = value;
            }
            return;
        }
        if (kind == "bouncer" || kind == "bouncer-list")
            peersDirty_ = true;
        if (kind == "isupport") {
            const string advertised = tag(e, "soju.im/FILEHOST");
            if (n.fileHost != advertised) {
                n.fileHost = advertised;
                ++n.sessionGeneration;
                // FILEHOST revokes upload grants, not an IRC command's connection identity.
                for (auto &[id, origin] : commandOrigins_)
                    if (origin.server == e.server)
                        origin.sessionGeneration = n.sessionGeneration;
                if (model.whoisProfile.server == e.server)
                    model.whoisProfile.sessionGeneration = n.sessionGeneration;
                if (model.channelTools.server == e.server)
                    model.channelTools.sessionGeneration = n.sessionGeneration;
                if (model.channelDirectory.server == e.server &&
                    model.channelDirectory.sessionGeneration + 1 == n.sessionGeneration)
                    model.channelDirectory.sessionGeneration = n.sessionGeneration;
            }
            auto snapshot = [&](auto &values, const string &key, bool emptyIsValue = false) {
                auto found = e.tags.find(key);
                if (found == e.tags.end() || (!emptyIsValue && found->second.empty()))
                    values.erase(e.server);
                else
                    values[e.server] = found->second;
            };
            const auto previousCaseMapping = n.caseMapping;
            snapshot(caseMapping_, "CASEMAPPING");
            n.caseMapping = caseMapping_.contains(e.server) ? caseMapping_.at(e.server) : "rfc1459";
            if (n.caseMapping != previousCaseMapping)
                invalidateDcc(e.server);
            snapshot(channelTypes_, "CHANTYPES", true);
            n.channelTypes = channelTypes_.contains(e.server) ? channelTypes_.at(e.server) : "#&+!";
            std::array<char, channelListKinds.size()> oldListModes{};
            for (size_t i = 0; i < channelListKinds.size(); ++i)
                oldListModes[i] = channelListMode(n, channelListKinds[i].key);
            const auto prefix = e.tags.contains("PREFIX") ? tag(e, "PREFIX") : "(ov)@+";
            if (n.prefixModes != prefix) {
                for (auto &[id, room] : model.buffers)
                    if (room.server == e.server) {
                        for (auto &nick : room.nicks)
                            nick.prefix.clear();
                        if (auto cached = namesCache_.find(id); cached != namesCache_.end())
                            for (auto &nick : cached->second)
                                nick.prefix.clear();
                    }
            }
            n.prefixModes = prefix;
            n.channelModeTypes =
                e.tags.contains("CHANMODES") ? tag(e, "CHANMODES") : "b,k,l,imnpst";
            n.banExceptionMode = advertisedListMode(tag(e, "EXCEPTS"), 'e');
            n.inviteExceptionMode = advertisedListMode(tag(e, "INVEX"), 'I');
            if (auto &tools = model.channelTools; tools.server == e.server)
                for (size_t i = 0; i < channelListKinds.size(); ++i)
                    if (oldListModes[i] != channelListMode(n, channelListKinds[i].key)) {
                        tools.lists[i] = {};
                        ++tools.revision;
                    }
            n.clientTagDeny = tag(e, "CLIENTTAGDENY");
            if (const auto refs = e.tags.find("MSGREFTYPES"); refs != e.tags.end())
                historyReferences_[e.server] = refs->second;
            else
                historyReferences_.erase(e.server);
            vector<std::pair<string, string>> renamed;
            for (const auto &[id, b] : model.buffers)
                if (b.server == e.server && id != e.server + "/" + fold(e.server, b.target))
                    renamed.emplace_back(id, b.target);
            for (const auto &[id, target] : renamed)
                renameBuffer(id, target);
            for (auto &[id, b] : model.buffers)
                if (b.server == e.server)
                    recount(b);
            return;
        }
        if (!e.history && upper(tag(e, "command")) == "MODE" && e.params.size() >= 2 &&
            channel(e.server, e.params[0])) {
            auto &room = buffer(e.server, e.params[0]);
            const auto modes = channelStatusModes(n);
            const std::string_view prefixes =
                std::string_view(n.prefixModes)
                    .substr(modes.empty() ? n.prefixModes.size() : modes.size() + 2);
            auto &tools = model.channelTools;
            const bool panel = tools.server == e.server && tools.buffer == room.id &&
                               tools.sessionGeneration == n.sessionGeneration;
            bool adding = true;
            size_t argument = 2;
            for (const char mode : e.params[1]) {
                if (mode == '+') {
                    adding = true;
                    continue;
                }
                if (mode == '-') {
                    adding = false;
                    continue;
                }
                const auto status = modes.find(mode);
                const auto group = channelModeGroup(n, mode);
                if (status == string::npos && group < 0)
                    break;
                const bool parameter =
                    status != string::npos || group == 0 || group == 1 || (adding && group == 2);
                string value;
                if (parameter) {
                    if (argument >= e.params.size())
                        continue;
                    value = e.params[argument++];
                }
                if (panel && status == string::npos && group >= 0) {
                    if (group == 0) {
                        for (size_t i = 0; i < channelListKinds.size(); ++i) {
                            if (channelListMode(n, channelListKinds[i].key) != mode)
                                continue;
                            if (!channelMaskToken(value))
                                break;
                            auto &list = tools.lists[i];
                            if (tools.open && list.known) {
                                std::erase_if(list.entries,
                                              [&](const auto &entry) { return entry.mask == value; });
                                if (adding) {
                                    if (list.entries.size() == channelListLimit) {
                                        list.known = false;
                                        list.entries.clear();
                                        list.error = "Server list exceeds display limit";
                                    } else {
                                        list.entries.push_back({value, e.nick, e.timestamp});
                                    }
                                }
                                ++tools.revision;
                            }
                            if (const auto pending = commandOrigins_.find(list.request);
                                list.loading && pending != commandOrigins_.end()) {
                                auto &origin = pending->second;
                                if (adding) {
                                    origin.removedMasks.erase(value);
                                    origin.masks.insert_or_assign(
                                        value, ChannelMask{{}, e.nick, e.timestamp});
                                } else {
                                    origin.masks.erase(value);
                                    origin.removedMasks.insert(value);
                                }
                                if (origin.masks.size() + origin.removedMasks.size() >
                                    channelListLimit)
                                    finishChannelQuery(list.request, "Server list exceeds display limit");
                            }
                            break;
                        }
                    } else if (tools.open && tools.modesKnown) {
                        if (adding)
                            tools.modes[mode] = mode == 'k' ? "" : value;
                        else
                            tools.modes.erase(mode);
                        ++tools.revision;
                    }
                }
                if (status != string::npos && status < prefixes.size()) {
                    for (auto &nick : room.nicks)
                        if (fold(e.server, nick.name) == fold(e.server, value)) {
                            std::erase(nick.prefix, prefixes[status]);
                            if (adding)
                                nick.prefix += prefixes[status];
                            std::sort(nick.prefix.begin(), nick.prefix.end(), [&](char a, char b) {
                                return prefixes.find(a) < prefixes.find(b);
                            });
                        }
                }
                if (mode == 'b' && adding) {
                    auto ban = e;
                    ban.type = "ban";
                    ban.target = room.target;
                    ban.tags["force-presence"] = "1";
                    presence(room, ban, e.nick + " banned " + value);
                }
            }
        }
        if (kind == "account" || kind == "setname" || kind == "chghost") {
            if (e.history)
                return;
            for (auto &[id, b] : model.buffers)
                if (b.server == e.server)
                    for (auto &nick : b.nicks)
                        if (fold(e.server, nick.name) == fold(e.server, e.nick) &&
                            kind == "account") {
                            nick.account = tag(e, "account");
                            if (nick.account.empty() && !e.text.empty() && e.text != "*")
                                nick.account = e.text;
                            if (nick.account == "*")
                                nick.account.clear();
                        }
            return;
        }
        if (kind == "bouncer" || kind == "bouncer-list" || kind == "bouncer-ack" ||
            kind == "bouncer-fail") {
            const bool root =
                std::any_of(model.servers.begin(), model.servers.end(),
                            [&](const auto &s) { return s.name == e.server && s.sojuAccount; });
            if (!root)
                return;
            if (kind == "bouncer-list") {
                if (tag(e, "phase") == "begin") {
                    sojuCatalogSeen_[e.server].clear();
                    sojuCatalogBatch_[e.server] = e.id;
                    n.sojuDiscoveryComplete = false;
                } else if (tag(e, "phase") == "end" && sojuCatalogSeen_.contains(e.server) &&
                           sojuCatalogBatch_[e.server] == e.id) {
                    set<string> absent;
                    for (const auto &[id, info] : n.sojuNetworks)
                        if (!sojuCatalogSeen_.at(e.server).contains(id))
                            absent.insert(id);
                    for (const auto &s : model.servers)
                        if (s.sojuParent == e.server &&
                            !sojuCatalogSeen_.at(e.server).contains(s.sojuNetworkId))
                            absent.insert(s.sojuNetworkId);
                    for (const auto &id : absent) {
                        n.sojuNetworks.erase(id);
                        retireSoju(e.server, id);
                    }
                    sojuCatalogSeen_.erase(e.server);
                    sojuCatalogBatch_.erase(e.server);
                    n.sojuDiscoveryComplete = true;
                    synchronizeSoju(e.server);
                    save();
                }
            } else if (kind == "bouncer") {
                if (flag(e, "deleted")) {
                    n.sojuNetworks.erase(e.id);
                    retireSoju(e.server, e.id);
                } else {
                    if (sojuCatalogSeen_.contains(e.server))
                        sojuCatalogSeen_[e.server].insert(e.id);
                    auto &info = n.sojuNetworks[e.id];
                    info.id = e.id;
                    for (const auto &[key, value] : e.tags) {
                        if (key == "kind" || key == "command" || key == "batch" ||
                            key == "source-order" || key == "label")
                            continue;
                        if (value.empty())
                            info.attributes.erase(key);
                        else
                            info.attributes[key] = value;
                    }
                    synchronizeSoju(e.server);
                }
                save();
            } else {
                if (kind == "bouncer-fail" && tag(e, "command") == "LISTNETWORKS") {
                    n.sojuDiscoveryComplete = false;
                    n.sojuMutationError = "Soju rejected network discovery";
                    return;
                }
                auto pending = sojuMutations_.find(e.server);
                if (pending == sojuMutations_.end() || pending->second.first != tag(e, "command") ||
                    (!pending->second.second.empty() && pending->second.second != e.id))
                    return;
                n.sojuMutationPending = false;
                n.sojuMutationSucceeded = kind == "bouncer-ack";
                n.sojuMutationError =
                    kind == "bouncer-fail" ? "Soju rejected the network operation" : "";
                n.sojuMutationId = e.id;
                if (kind == "bouncer-ack" && tag(e, "command") == "DELNETWORK") {
                    n.sojuNetworks.erase(e.id);
                    retireSoju(e.server, e.id);
                    save();
                }
                sojuMutations_.erase(pending);
            }
            return;
        }
        if (kind == "netsplit" || kind == "netjoin")
            return; // Individual batch members carry the affected nicks.
        if (kind == "latency" || !tag(e, "latency").empty()) {
            try {
                n.latency = std::stod(tag(e, "latency").empty() ? e.text : tag(e, "latency"));
            } catch (const std::exception &) {
            }
            return;
        }
        if (kind == "rename") {
            if (e.params.size() < 2 || !channel(e.server, e.params[0]) ||
                !channel(e.server, e.params[1]))
                return;
            const string previous = e.params[0], target = e.params[1];
            if (!e.history) {
                const string id = buffer(e.server, previous).id;
                renameBuffer(id, target);
            }
            auto &renamed = buffer(e.server, e.history ? e.target : target);
            auto notice = e;
            notice.tags["force-presence"] = "1";
            presence(renamed, notice,
                     e.nick + " renamed " + previous + " to " + target +
                         (e.text.empty() ? "" : " — " + e.text),
                     false);
            return;
        }
        if (routedCommand)
            return;
        auto &b = buffer(e.server, kind == "search" ? "*search*" : "*server*",
                         kind == "search" ? "search" : "server");
        Message m;
        m.id = e.id.empty() ? localId() : e.id;
        m.nick = e.nick;
        m.text = eventBody(e);
        m.time = e.time;
        m.timestamp = e.timestamp > 0 ? e.timestamp : (e.history ? 0 : epoch());
        m.arrival = model.now;
        m.history = e.history;
        m.presence = true;
        if (!m.text.empty())
            insert(b, std::move(m), kind != "search");
        return;
    }
    if (e.type == "nick") {
        if (e.history) {
            if (!e.target.empty())
                presence(buffer(e.server, e.target), e, e.nick + " is now known as " + e.text);
            return;
        }
        const auto old = fold(e.server, e.nick), replacement = fold(e.server, e.text);
        if (old != replacement) {
            if (!e.nick.empty()) invalidateDcc(e.server, e.nick);
            if (!e.text.empty()) invalidateDcc(e.server, e.text);
        }
        if (model.whoisProfile.server == e.server &&
            fold(e.server, model.whoisProfile.target) == old && old != replacement)
            clearWhoisMetadata();
        if (old == fold(e.server, n.nick))
            n.nick = e.text;
        vector<string> queries;
        for (auto &[id, b] : model.buffers)
            if (b.server == e.server) {
                bool member = false;
                for (auto &nick : b.nicks)
                    if (fold(e.server, nick.name) == old) {
                        nick.name = e.text;
                        member = true;
                    }
                if (b.kind == "query" && fold(e.server, b.target) == old) {
                    queries.push_back(id);
                    member = true;
                }
                auto a = activity_.find(id + "\n" + old);
                if (a != activity_.end() && old != replacement) {
                    auto &dest = activity_[id + "\n" + replacement];
                    dest.insert(dest.end(), a->second.begin(), a->second.end());
                    std::sort(dest.begin(), dest.end());
                    while (dest.size() > 5)
                        dest.pop_front();
                    activity_.erase(a);
                }
                auto typing = std::find_if(b.typing.begin(), b.typing.end(), [&](const auto &item) {
                    return fold(e.server, item.first) == old;
                });
                if (typing != b.typing.end()) {
                    const auto at = typing->second;
                    b.typing.erase(typing);
                    b.typing[e.text] = at;
                }
                if (member)
                    presence(b, e, e.nick + " is now known as " + e.text);
            }
        for (const auto &id : queries) {
            if (auto *b = findBuffer(id); b && old != replacement) {
                b->peerPresence = PeerPresence::Unknown;
                b->profileName.clear();
                clearAvatar(*b);
            }
            renameBuffer(id, e.text);
        }
        return;
    }
    if (e.type == "quit" || e.type == "away") {
        const bool quit = e.type == "quit";
        if (e.history) {
            if (quit && !e.target.empty())
                groupPresence(e, false, tag(e, "batch-type") == "netsplit");
            return;
        }
        const auto sender = fold(e.server, e.nick);
        if (quit && !e.nick.empty())
            invalidateDcc(e.server, e.nick);
        if (!quit && e.own && tag(e, "command") == "AWAY") {
            const auto previous = away_.find(e.server);
            if (tag(e, "away") == "1") {
                if (previous == away_.end() || previous->second != AwayState::Automatic ||
                    e.text != idleAwayReason)
                    away_.insert_or_assign(e.server, AwayState::Manual);
            } else if (desktopIdle_)
                away_.insert_or_assign(e.server, AwayState::ManualBack);
            else
                away_.erase(e.server);
        }
        if (quit && model.whoisProfile.server == e.server &&
            fold(e.server, model.whoisProfile.target) == sender)
            clearWhoisMetadata();
        for (auto &[id, b] : model.buffers)
            if (b.server == e.server) {
                auto nick = std::find_if(b.nicks.begin(), b.nicks.end(), [&](const auto &value) {
                    return fold(e.server, value.name) == sender;
                });
                if (!quit) {
                    if (nick != b.nicks.end())
                        nick->away = flag(e, "away") || (!e.text.empty() && tag(e, "away") != "0");
                    continue;
                }
                if (nick != b.nicks.end() ||
                    (b.kind == "query" && fold(e.server, b.target) == sender))
                    std::erase_if(b.typing, [&](const auto &item) {
                        return fold(e.server, item.first) == sender;
                    });
                if (nick == b.nicks.end())
                    continue;
                b.nicks.erase(nick);
                auto event = e;
                event.target = b.target;
                groupPresence(event, false, tag(e, "batch-type") == "netsplit");
            }
        return;
    }
    const bool actorEvent = e.type == "typing" || e.type == "reaction" || e.type == "redact";
    if (actorEvent && !e.nick.empty() && !e.own &&
        fold(e.server, e.target) == fold(e.server, n.nick))
        e.target = e.nick;
    const bool foolish = actorEvent && !e.own && isFool(model, e.server, e.nick);
    if (e.type == "typing" && foolish) {
        if (auto *chat = findBuffer(e.server + "/" + fold(e.server, e.target)))
            std::erase_if(chat->typing, [&](const auto &item) {
                return fold(e.server, item.first) == fold(e.server, e.nick);
            });
        return;
    }
    if (e.type == "history_begin" || e.type == "history_end")
        e.label = historyOwner(e);
    const bool searchBatch =
        (e.type == "history_begin" || e.type == "history_end") && tag(e, "direction") == "search";
    if (searchBatch) {
        const auto request = searchRequests_.find(e.server);
        if (request == searchRequests_.end() || request->second.label != historyOwner(e) ||
            request->second.session != n.sessionGeneration)
            return;
    }
    if (tag(e, "direction") == "around" &&
        (!searchJump_ || searchJump_->label != e.label || searchJump_->server != e.server))
        return;
    if ((e.type == "history_begin" || e.type == "history_end") && flag(e, "initial") &&
        !initialHistory_.contains(e.label))
        return; // Closed/cancelled conversations must not be recreated by late batches.
    if (searchBatch)
        e.target = "*search*";
    auto &b = buffer(e.server, e.target.empty() ? "*server*" : e.target,
                     searchBatch        ? "search"
                     : e.target.empty() ? "server"
                                        : "",
                     foolish);
    if (e.type == "history_begin") {
        b.loading = true;
        if (!e.label.empty())
            activeHistory_[e.label] = b.id;
        return;
    }
    if (e.type == "history_end") {
        initialHistory_.erase(e.label);
        if (!e.label.empty())
            activeHistory_.erase(e.label);
        b.loading = std::any_of(activeHistory_.begin(), activeHistory_.end(), [&](const auto &v) {
            return v.second == b.id && !initialHistory_.contains(v.first);
        });
        if (searchBatch)
            searchRequests_.erase(e.server);
        if (searchJump_ && e.label == searchJump_->label) {
            const auto jump = *searchJump_;
            cancelSearchJump();
            const auto *source = findBuffer(jump.sourceBuffer);
            const auto *search = findBuffer(jump.searchBuffer);
            const auto *original = sourceMessage(model, jump.sourceBuffer, jump.matchedId);
            if (source && !sourceBodyVisible(model, *source, jump.row.nick, jump.row.own))
                return;
            const bool rowPresent =
                search && std::any_of(search->messages.begin(), search->messages.end(),
                                      [&](const Message &row) {
                                          return row.id == jump.row.id && !row.deleted &&
                                                 !row.presence && !row.pending &&
                                                 row.sourceBuffer == jump.sourceBuffer &&
                                                 row.sourceServer == jump.server &&
                                                 row.sourceTarget == jump.target &&
                                                 row.sourceId == jump.row.sourceId &&
                                                 row.text == jump.row.text &&
                                                 row.reply == jump.row.reply &&
                                                 row.nick == jump.row.nick &&
                                                 row.time == jump.row.time &&
                                                 row.action == jump.row.action;
                                      });
            if (tag(e, "error").empty() && !flag(e, "cancelled") && jump.matches == 1 && source &&
                source->server == jump.server && source->target == jump.target &&
                n.sessionGeneration == jump.session && model.activeBuffer == jump.searchBuffer &&
                rowPresent && original && !original->deleted && !original->presence &&
                !original->pending && original->nick == jump.row.nick &&
                original->text == jump.row.text && original->reply == jump.row.reply &&
                original->time == jump.row.time && original->action == jump.row.action) {
                jumpSource(jump.sourceBuffer, jump.matchedId);
            } else if (tag(e, "error").empty() && !flag(e, "cancelled")) {
                report("Original message not found in history", jump.server);
            }
        }
        if (!tag(e, "error").empty() && !flag(e, "cancelled"))
            report("History: " + tag(e, "error"), e.server);
        return;
    }
    if (e.type == "names") {
        if (e.history)
            return;
        if (!namesInProgress_.contains(b.id)) {
            namesInProgress_.insert(b.id);
            namesCache_[b.id] = b.nicks;
            b.nicks.clear();
        }
        const auto modes = channelStatusModes(n);
        const std::string_view prefixes =
            std::string_view(n.prefixModes)
                .substr(modes.empty() ? n.prefixModes.size() : modes.size() + 2);
        for (auto value : e.params) {
            Nick nick;
            while (!value.empty() && prefixes.find(value.front()) != string::npos) {
                nick.prefix += value.front();
                value.erase(value.begin());
            }
            auto bang = value.find('!');
            nick.name = value.substr(0, bang);
            if (nick.name.empty())
                continue;
            auto previous = std::find_if(
                namesCache_[b.id].begin(), namesCache_[b.id].end(), [&](const auto &old) {
                    return fold(e.server, old.name) == fold(e.server, nick.name);
                });
            if (previous != namesCache_[b.id].end()) {
                nick.account = previous->account;
                nick.away = previous->away;
                nick.arrived = previous->arrived;
            }
            auto found = std::find_if(b.nicks.begin(), b.nicks.end(), [&](const auto &old) {
                return fold(e.server, old.name) == fold(e.server, nick.name);
            });
            if (found == b.nicks.end())
                b.nicks.push_back(std::move(nick));
            else
                found->prefix = nick.prefix;
        }
        if (flag(e, "complete")) {
            namesInProgress_.erase(b.id);
            namesCache_.erase(b.id);
        }
        return;
    }
    if (e.type == "join") {
        e.own = e.own || fold(e.server, e.nick) == fold(e.server, n.nick);
        if (!e.history) {
            auto nick = std::find_if(b.nicks.begin(), b.nicks.end(), [&](const auto &old) {
                return fold(e.server, old.name) == fold(e.server, e.nick);
            });
            if (nick == b.nicks.end()) {
                b.nicks.push_back({e.nick, tag(e, "account"), "", false, model.now});
                nick = std::prev(b.nicks.end());
            } else
                nick->account = tag(e, "account");
            if (nick->account == "*")
                nick->account.clear();
            if (e.own) {
                b.joined = true;
                if (!n.firstChannel.empty() &&
                    fold(e.server, e.target) == fold(e.server, n.firstChannel)) {
                    n.firstChannel.clear();
                    n.firstChannelError.clear();
                    const auto server =
                        std::find_if(model.servers.begin(), model.servers.end(),
                                     [&](const auto &s) { return s.name == e.server; });
                    if (server != model.servers.end() &&
                        std::none_of(server->channels.begin(), server->channels.end(),
                                     [&](const auto &target) {
                                         return fold(e.server, target) == fold(e.server, b.target);
                                     }))
                        server->channels.push_back(b.target);
                    if (server != model.servers.end() && !model.onboardingNetwork.empty() &&
                        (server->name == model.onboardingNetwork ||
                         server->sojuParent == model.onboardingNetwork) &&
                        model.activeBuffer == e.server + "/*server*") {
                        model.activeBuffer = b.id;
                        model.onboardingNetwork.clear();
                    }
                }
                requestHistory(b, "", true);
            }
        }
        if (tag(e, "batch-type") == "netjoin") {
            groupPresence(e, true, true);
            return;
        }
        presence(b, e, e.nick + " joined " + b.target);
        return;
    }
    if (e.type == "part" || e.type == "kick") {
        string victim =
            e.type == "kick" ? (e.params.size() > 1 ? e.params[1] : tag(e, "victim")) : e.nick;
        if (victim.empty())
            victim = e.nick;
        if (!e.history && fold(e.server, victim) == fold(e.server, n.nick)) {
            for (auto &send : waitingSends_)
                if (send.buffer == b.id)
                    send.deadline = model.now;
            b.joined = false;
            b.nicks.clear();
            b.typing.clear();
            namesCache_.erase(b.id);
            namesInProgress_.erase(b.id);
            if (model.channelTools.buffer == b.id) {
                invalidateChannelTools("Channel is no longer joined");
                model.channelTools.open = false;
            }
            cancelHistory(b);
            clearAvatar(b);
            for (auto &s : model.servers)
                if (s.name == e.server)
                    std::erase_if(s.channels, [&](const auto &target) {
                        return fold(e.server, target) == fold(e.server, b.target);
                    });
        } else if (!e.history) {
            std::erase_if(b.nicks, [&](const auto &nick) {
                return fold(e.server, nick.name) == fold(e.server, victim);
            });
            std::erase_if(b.typing, [&](const auto &item) {
                return fold(e.server, item.first) == fold(e.server, victim);
            });
        }
        if (e.type == "kick") {
            // Kicks are moderation events, not optional SMART presence noise.
            auto event = e;
            event.tags["force-presence"] = "1";
            event.tags["victim"] = victim;
            presence(b, event,
                     victim + " was kicked by " + e.nick + (e.text.empty() ? "" : " — " + e.text));
        } else
            presence(b, e, e.nick + " left " + b.target + (e.text.empty() ? "" : " — " + e.text));
        return;
    }
    if (e.type == "topic_current" || e.type == "topic") {
        if (!e.history)
            b.topic = e.text;
        return;
    }
    if (e.type == "typing") {
        std::erase_if(b.typing, [&](const auto &item) {
            return fold(e.server, item.first) == fold(e.server, e.nick);
        });
        if (model.settings.typingReceive && e.text == "active" && !e.own &&
            fold(e.server, e.nick) != fold(e.server, n.nick))
            b.typing[e.nick] = model.now;
        return;
    }
    if (e.type == "read") {
        if (b.kind == "search")
            return;
        const auto incoming = irc::parseTimestampParts(e.text);
        if (!incoming)
            return;
        if (const auto current = readPosition(b);
            current && std::tie(incoming->seconds, incoming->nanoseconds) <=
                           std::tie(std::get<0>(current->first), std::get<1>(current->first)))
            return;
        b.readMarker = e.text;
        recount(b);
        if (savingAllowed_)
            try {
                storage_.read(b.id, b.readMarker, b.unread);
            } catch (const std::exception &error) {
                report(error.what(), b.server);
            }
        return;
    }
    if (e.type == "reaction" || e.type == "redact") {
        auto position = std::find_if(b.messages.begin(), b.messages.end(),
                                     [&](const auto &value) { return value.id == e.id; });
        std::optional<Message> durable;
        Message *m = position == b.messages.end() ? nullptr : &*position;
        if (auto source = unsavedSources_.find(b.id); source != unsavedSources_.end())
            for (const auto &row : source->second.messages)
                if (row.id == e.id) {
                    if (!m) {
                        durable = row;
                        m = &*durable;
                    } else if (row.deleted) {
                        m->deleted = true;
                        m->text.clear();
                        m->reactions.clear();
                        ++b.messagesContentRevision;
                    }
                    break;
                }
        if (!m && savingAllowed_) {
            durable = storage_.message(b.id, e.id);
            if (durable)
                m = &*durable;
        }
        if (!m && e.type == "redact" && !e.id.empty()) {
            durable.emplace();
            durable->id = e.id;
            durable->history = true;
            m = &*durable;
        }
        if (!m)
            return; // A reaction outside retained local history has no retained row.
        bool changed = false;
        if (e.type == "redact") {
            changed = !m->deleted;
            m->deleted = true;
            if (model.pendingSourceJump.buffer == b.id && model.pendingSourceJump.message == e.id) {
                model.pendingSourceJump.buffer.clear();
                model.pendingSourceJump.message.clear();
                ++model.pendingSourceJump.revision;
            }
            m->text.clear();
            m->reactions.clear();
        } else if (!m->deleted && !e.text.empty()) {
            bool remove = flag(e, "remove");
            if (m->own && !e.own && !e.nick.empty() && savingAllowed_ && m->storageSequence &&
                fold(e.server, e.nick) != fold(e.server, model.networks[e.server].nick)) {
                try {
                    const auto activity = storage_.recordReaction(b.id, *m, e, fold(e.server, e.nick));
                    if (!activity)
                        return;
                    remove = !*activity;
                } catch (const std::exception &error) {
                    report(error.what(), b.server);
                }
            }
            auto &reactors = m->reactions[e.text];
            auto who = std::find_if(reactors.begin(), reactors.end(), [&](const auto &name) {
                return fold(e.server, name) == fold(e.server, e.nick);
            });
            if (remove) {
                if (who != reactors.end()) {
                    reactors.erase(who);
                    changed = true;
                }
                if (reactors.empty())
                    m->reactions.erase(e.text);
            } else if (who == reactors.end()) {
                reactors.push_back(e.nick);
                changed = true;
            }
        }
        const bool inMemory = position != b.messages.end();
        if (changed) {
            store(b, *m, true);
            if (inMemory && e.type == "redact" && !m->presence) {
                ++b.participationRevision;
                const string prefix = b.id + "\n";
                std::erase_if(activity_,
                              [&](const auto &entry) { return entry.first.starts_with(prefix); });
                // Redaction is rare: replay retained evidence and structured nick
                // changes for this buffer, never rescan history on ordinary appends.
                for (const auto &row : b.messages) {
                    if (row.deleted)
                        continue;
                    if (row.activity == ActivityKind::Nick && !row.activityTarget.empty()) {
                        const auto old = prefix + fold(b.server, row.nick);
                        const auto replacement = prefix + fold(b.server, row.activityTarget);
                        auto previous = activity_.find(old);
                        if (previous != activity_.end() && old != replacement) {
                            auto &dest = activity_[replacement];
                            dest.insert(dest.end(), previous->second.begin(),
                                        previous->second.end());
                            std::sort(dest.begin(), dest.end());
                            while (dest.size() > 5)
                                dest.pop_front();
                            activity_.erase(previous);
                        }
                    } else
                        activity(b, row);
                }
            }
            if (inMemory && !flag(e, "rollback") &&
                (e.type != "reaction" || sourceBodyVisible(model, b, m->nick, m->own)))
                effect(e, b);
        }
        return;
    }
    if (!e.text.empty()) {
        Message m;
        m.id = localId();
        m.text = e.text;
        m.presence = true;
        m.history = e.history;
        m.timestamp = e.timestamp > 0 ? e.timestamp : (e.history ? 0 : epoch());
        m.arrival = model.now;
        insert(b, std::move(m));
    }
}
bool Application::markRead(Buffer &b, bool includeStored, std::string_view through) {
    if (!inReadAllScope(b))
        return true;
    string marker;
    std::optional<ReadPosition> position;
    int unread = 0;
    try {
        position = readPosition(b);
        const Message *newest = nullptr;
        bool seen = false;
        for (size_t n = b.messages.size(); n > 0; --n) {
            const auto &row = b.messages[n - 1];
            if (!through.empty() && row.id != through)
                continue;
            seen = true;
            if (!row.pending && !row.presence && row.sendStatus != SendStatus::Failed &&
                row.sendStatus != SendStatus::Unknown &&
                (!position || afterMessageReadPosition(row, n - 1, *position))) {
                position = readRowPosition(row, n - 1);
                newest = &row;
            }
        }
        marker = b.readMarker;
        if (newest) {
            marker = "local:" + newest->id;
            if (const auto time = irc::parseTimestampParts(newest->time);
                time && time->seconds == std::get<0>(position->first)) {
                const auto inclusive = timestampReadPosition(*time);
                const bool unreadTie =
                    !through.empty() && std::ranges::any_of(b.messages, [&](const auto &row) {
                        return row.id != newest->id && !row.pending && !row.presence &&
                               afterMessageReadPosition(row, lastReadIndex, *position) &&
                               !afterMessageReadPosition(row, lastReadIndex, inclusive);
                    });
                if (!unreadTie) {
                    position = inclusive;
                    marker = newest->time;
                }
            }
        } else if (!through.empty() && !seen && savingAllowed_) {
            string requested = "local:" + string(through);
            if (const auto stored = storage_.readPosition(b.id, requested);
                stored && (!position || *stored > position->first)) {
                position = ReadPosition{*stored, lastReadIndex};
                marker = std::move(requested);
            }
        }
        if (includeStored && savingAllowed_)
            if (auto stored = storage_.latestReadBoundary(b.id);
                stored && (!position || stored->position > position->first)) {
                position = ReadPosition{stored->position, lastReadIndex};
                marker = std::move(stored->marker);
            }
        if (!through.empty()) {
            if (marker == b.readMarker)
                return true;
            unread = unreadAfter(b, position);
        }
        if (marker == b.readMarker && !b.unread)
            return true;
        if (savingAllowed_)
            storage_.read(b.id, marker, unread);
    } catch (const std::exception &e) {
        report(e.what(), b.server);
        return false;
    }
    const bool advanced = marker != b.readMarker;
    b.readMarker = std::move(marker);
    b.unread = unread;
    b.readKey = position ? std::optional(position->first) : std::nullopt;
    const auto network = model.networks.find(b.server);
    if (advanced && (b.kind == "channel" || b.kind == "query") &&
        irc::parseTimestampParts(b.readMarker) && network != model.networks.end() &&
        network->second.state == "Ready")
        try {
            if (auto c = client(b.server))
                c->markRead(b.target, b.readMarker);
        } catch (const std::exception &e) {
            report(e.what(), b.server);
            return false;
        }
    return true;
}
void Application::clear(Buffer *b) {
    if (deferredHistoryEnd_ || !clientEvents_.empty()) {
        const auto id = b ? b->id : string{};
        drainClients(EventClock::time_point::max());
        if (!id.empty() && !(b = findBuffer(id)))
            return;
    }
    if (savingAllowed_)
        try {
            if (b)
                storage_.clearHistory(b->id);
            else
                storage_.clearHistory();
        } catch (const std::exception &e) {
            report(e.what(), b ? b->server : "");
            return;
        }
    if (!b) {
        ++model.chatSummaryResetRevision;
        for (const auto &[server, network] : model.networks)
            cancelHistorySession(server);
    }
    if (searchJump_ &&
        (!b || searchJump_->sourceBuffer == b->id || searchJump_->searchBuffer == b->id))
        cancelSearchJump();
    ++mentionsLiveRevision_;
    if (!b || model.pendingSourceJump.buffer == b->id) {
        model.pendingSourceJump.buffer.clear();
        model.pendingSourceJump.message.clear();
        ++model.pendingSourceJump.revision;
    }
    if (b)
        unsavedSources_.erase(b->id);
    else
        unsavedSources_.clear();
    for (auto &[label, queued] : queuedSends_)
        if (!b || queued.buffer == b->id)
            queued.stored = false;
    for (auto &[id, value] : model.buffers)
        if (!b || id == b->id) {
            cancelHistory(value);
            const auto removed = std::erase_if(value.messages, [](const Message &row) {
                return !localOutboxDraft(row) &&
                       !(row.pending && row.label.starts_with(outboxLabelPrefix));
            });
            if (value.kind != "search" && value.kind != "mentions" && value.kind != "summary")
                messageCount_ -= removed;
            if (removed)
                reviseMessages(value);
            value.historyState = {};
            value.unread = 0;
            value.readMarker.clear();
            value.readKey.reset();
        }
    if (!b) {
        activity_.clear();
        pending_.clear();
    } else {
        std::erase_if(activity_,
                      [&](const auto &entry) { return entry.first.starts_with(b->id + "\n"); });
        std::erase_if(pending_, [&](const auto &entry) { return entry.second.buffer == b->id; });
    }
}
void Application::send(Buffer &b, const string &text, const string &reply, bool isAction,
                       const string &origin, const string &fallbackNick,
                       std::optional<TypedFormatting> formatting, const string &commandText,
                       std::optional<SendHandoff> handoff, const string &submission) {
    if (text.empty())
        return;
    const string actionText = isAction ? "/me " + text : string{};
    const string &recovered = !commandText.empty() ? commandText : isAction ? actionText : text;
    auto *c = client(b.server);
    const auto network = model.networks.find(b.server);
    const bool ready = c && network != model.networks.end() && network->second.state == "Ready";
    if (b.kind != "channel" && b.kind != "query") {
        restoreDraft(b, recovered, true);
        report("Choose a conversation before sending", b.server, origin);
        return;
    }
    if (reply.starts_with("local:")) {
        restoreDraft(b, recovered, true);
        report("Cannot reply until this message has a server ID", b.server, origin);
        return;
    }
    if (!reply.empty() || !fallbackNick.empty()) {
        const auto *parent = reply.empty() ? nullptr : sourceMessage(model, b.id, reply);
        const bool own =
            network != model.networks.end() &&
            irc::casefoldEqual(network->second.nick, fallbackNick, network->second.caseMapping);
        const auto display = parent ? effectiveFoolDisplay(model, b, parent->nick, parent->own)
                                    : effectiveFoolDisplay(model, b, fallbackNick, own);
        if ((!reply.empty() && (!parent || parent->presence || parent->pending)) ||
            display == FoolDisplay::Hidden) {
            restoreDraft(b, recovered, true);
            report("Reply source is unavailable. Send without a reply to continue.", b.server,
                   origin);
            return;
        }
    }
    const auto mode = formatting.value_or(model.settings.typedFormatting);
    std::optional<string> formatted;
    if (mode != TypedFormatting::Off &&
        text.find_first_of(mode == TypedFormatting::All ? "\\*_~`$" : "\\*_~`") != text.npos &&
        (b.kind != "query" || !serviceMessage(b.target, text)))
        formatted = formatTypedBody(text, mode);
    const string &body = formatted ? *formatted : text;
    if (!ready || !submission.empty() || (b.kind == "channel" && !b.joined)) {
        auto profile = outboxProfileKey(model, b.server);
        constexpr size_t byteLimit = 8 * 1024 * 1024;
        size_t bytes = body.size() + recovered.size();
        const char *rejection = nullptr;
        if (profile.empty())
            rejection =
                "No usable connection profile for this conversation. Text kept in your draft.";
        else if (bytes > byteLimit)
            rejection = "This message is too large for the send queue. Text kept in your draft.";
        else {
            for (const auto &send : waitingSends_)
                bytes += send.text.size() + send.raw.size();
            if (waitingSends_.size() >= 64 || bytes > byteLimit)
                rejection = "Send queue full. Wait for pending sends or clear failed messages to "
                            "make room.";
        }
        if (rejection) {
            restoreDraft(b, recovered, true);
            report(rejection, b.server, origin);
            return;
        }
        const string label =
            submission.empty() ? string(outboxLabelPrefix) + localId() : submission;
        if (std::ranges::find(b.messages, label, &Message::id) != b.messages.end())
            return;
        if (savingAllowed_)
            storage_.queueSend(b, label, recovered);
        Message row;
        row.id = row.label = label;
        row.nick = network == model.networks.end() ? "" : network->second.nick;
        row.text = body;
        row.reply = reply;
        row.timestamp = epoch();
        row.arrival = model.now;
        row.own = row.pending = true;
        row.action = isAction;
        row.handoff = handoff;
        row.sendStatus = SendStatus::Waiting;
        b.messages.push_back(std::move(row));
        ++messageCount_;
        waitingSends_.push_back({label, b.id, b.target, std::move(profile), body, recovered, reply,
                                 fallbackNick, model.now + 30, isAction});
        return;
    }
    const string label = localId();
    auto &queued = queuedSends_.emplace(label, QueuedSend{b.id, recovered, sequence_}).first->second;
    queued.handoff = handoff;
    try {
        queued.preserveRaw =
            !fallbackNick.empty() || !commandText.empty() || (formatted && *formatted != text);
        if (savingAllowed_)
            storage_.queueSend(b, label, recovered);
        if (isAction)
            c->command("/me " + b.target + " " + body, label);
        else
            c->send(b.target, body, reply, label, fallbackNick);
    } catch (const std::exception &error) {
        Event failed;
        failed.server = b.server;
        failed.label = label;
        recoverQueuedSends(failed, error.what());
        report(error.what(), b.server, origin);
        return;
    }
    if (model.settings.typingSend)
        try {
            c->typing(b.target, "done");
        } catch (const std::exception &error) {
            // The send is already queued; a typing failure must not resurrect its text.
            report(error.what(), b.server, origin);
        }
}
void Application::outboxGhost(Buffer &b, Event &e, const string &submission) {
    auto root =
        std::ranges::find(b.messages.rbegin(), b.messages.rend(), submission, &Message::label);
    if (root == b.messages.rend() || root->sendStatus == SendStatus::Confirmed)
        return;
    auto row = std::prev(root.base());
    while (row != b.messages.end() && submissionPart(row->label, submission) &&
           row->label != e.label)
        ++row;
    const auto waiting = std::ranges::find(waitingSends_, submission, &WaitingSend::label);
    const bool first = e.label == submission && waiting != waitingSends_.end() &&
                       !pending_.contains(b.id + "\n" + root->id);
    if (row == b.messages.end() || row->label != e.label) {
        const bool append = row == b.messages.end();
        Message part;
        part.id = part.label = e.label;
        part.own = true;
        part.timestamp = root->timestamp;
        part.arrival = root->arrival;
        row = b.messages.insert(row, std::move(part));
        ++messageCount_;
        if (!append)
            reviseMessages(b);
    }
    row->text = e.text;
    row->nick = e.nick;
    row->reply = e.reply;
    row->action = e.type == "action";
    row->pending = true;
    row->sendStatus = SendStatus::Queued;
    row->outboxStoreBlocked = true;
    pending_[b.id + "\n" + row->id] = {b.id, row->id, model.now, e.label};
    ++b.messagesContentRevision;
    if (first) {
        Event sound = e;
        sound.id = row->id;
        sound.type = "send";
        effect(sound, b);
    }
    if (!flag(e, "submission-complete"))
        return;
    if (savingAllowed_) {
        vector<Message *> parts;
        for (auto part = row;; --part) {
            parts.push_back(&*part);
            if (part->label == submission)
                break;
        }
        std::ranges::reverse(parts);
        try {
            storage_.storeOutboxParts(b, parts);
            for (auto *part : parts)
                part->outboxStoreBlocked = false;
        } catch (const std::exception &error) {
            report(error.what(), b.server);
        }
    }
    if (waiting != waitingSends_.end())
        waitingSends_.erase(waiting);
}
void Application::outboxNotSent(const Event &e) {
    const auto waiting = std::ranges::find(waitingSends_, e.label, &WaitingSend::label);
    if (waiting == waitingSends_.end())
        return;
    auto *b = findBuffer(waiting->buffer);
    if (!b || b->server != e.server)
        return;
    const auto row = std::ranges::find(b->messages, waiting->label, &Message::id);
    if (row == b->messages.end() || row->sendStatus != SendStatus::Queued ||
        pending_.contains(b->id + "\n" + row->id))
        return;
    if (savingAllowed_)
        try {
            storage_.restoreOutboxSend(*b, waiting->label, waiting->raw);
        } catch (const std::exception &error) {
            report(error.what(), b->server);
        }
    row->sendStatus = SendStatus::Failed;
    row->pending = false;
    ++b->messagesContentRevision;
}
void Application::flushWaitingSends() {
    set<string> busyBuffers;
    for (const auto &send : waitingSends_)
        if (const auto *b = findBuffer(send.buffer); b) {
            const auto row = std::ranges::find(b->messages.rbegin(), b->messages.rend(), send.label,
                                               &Message::id);
            if (row != b->messages.rend() && row->sendStatus == SendStatus::Queued)
                busyBuffers.insert(send.buffer);
        }
    map<string, string> profileKeys;
    for (auto it = waitingSends_.begin(); it != waitingSends_.end();) {
        auto *b = findBuffer(it->buffer);
        if (!b) {
            it = waitingSends_.erase(it);
            continue;
        }
        auto latest =
            std::ranges::find(b->messages.rbegin(), b->messages.rend(), it->label, &Message::id);
        if (latest == b->messages.rend()) {
            it = waitingSends_.erase(it);
            continue;
        }
        auto &row = *latest;
        if (row.sendStatus != SendStatus::Waiting) {
            ++it;
            continue;
        }
        bool rejected =
            model.now >= it->deadline || fold(b->server, it->target) != fold(b->server, b->target);
        auto *c = client(b->server);
        const auto n = model.networks.find(b->server);
        if (!rejected && (!c || n == model.networks.end() || n->second.state != "Ready" ||
                          (b->kind == "channel" && !b->joined) ||
                          clientEvents_.contains(b->server) || busyBuffers.contains(b->id))) {
            ++it;
            continue;
        }
        if (!rejected) {
            auto [key, missing] = profileKeys.try_emplace(b->server);
            if (missing)
                key->second = outboxProfileKey(model, b->server);
            rejected = key->second != it->profile || n->second.sojuSessionKey != it->profile;
        }
        if (!rejected && !it->reply.empty()) {
            const auto *parent = sourceMessage(model, b->id, it->reply);
            rejected =
                !parent || parent->presence || parent->pending || parent->deleted ||
                effectiveFoolDisplay(model, *b, parent->nick, parent->own) == FoolDisplay::Hidden;
        }
        row.sendStatus = rejected ? SendStatus::Failed : SendStatus::Queued;
        row.pending = !rejected;
        ++b->messagesContentRevision;
        if (!rejected) {
            bool handed = false;
            try {
                if (savingAllowed_) {
                    storage_.beginOutboxSend(*b, row);
                    handed = true;
                }
                c->send(b->target, it->text, it->reply, it->label, it->fallbackNick, it->action);
            } catch (const std::exception &error) {
                if (handed) {
                    Event failure;
                    failure.type = "outbox-not-sent";
                    failure.server = b->server;
                    failure.label = it->label;
                    outboxNotSent(failure);
                } else {
                    row.sendStatus = SendStatus::Failed;
                    row.pending = false;
                }
                report(error.what(), b->server);
                ++it;
                continue;
            }
            busyBuffers.insert(b->id);
            if (model.settings.typingSend)
                try {
                    c->typing(b->target, "done");
                } catch (const std::exception &error) {
                    report(error.what(), b->server);
                }
        }
        ++it;
    }
}
void Application::waitingSendAction(Buffer &b, const Action &a) {
    const auto row = std::ranges::find(b.messages, a.extra, &Message::id);
    if (row == b.messages.end() || !row->own || !row->label.starts_with(outboxLabelPrefix))
        return;
    const auto found = std::ranges::find(waitingSends_, row->label, &WaitingSend::label);
    if (a.type == "retry-send") {
        if (row->sendStatus != SendStatus::Failed || found == waitingSends_.end() ||
            found->buffer != b.id)
            return;
        found->deadline = model.now + 30;
        row->sendStatus = SendStatus::Waiting;
        row->pending = true;
        ++b.messagesContentRevision;
    } else if (row->sendStatus == SendStatus::Failed || row->sendStatus == SendStatus::Unknown) {
        if (savingAllowed_) {
            if (row->sendStatus == SendStatus::Failed)
                storage_.recoverSend(b, row->label);
            else
                storage_.eraseMessage(b.id, row->id);
        }
        if (found != waitingSends_.end())
            waitingSends_.erase(found);
        pending_.erase(b.id + "\n" + row->id);
        b.messages.erase(row);
        --messageCount_;
        reviseMessages(b);
    }
}
void Application::enqueueCommand(const Buffer &b, const string &line, const string &channelQuery,
                                 const string &channelTarget, char listMode) {
    auto c = client(b.server);
    if (!c)
        return;
    std::erase_if(commandOrigins_, [&](const auto &item) {
        if (model.now - item.second.started < 120)
            return false;
        finishChannelQuery(item.first, "Channel query timed out");
        return true;
    });
    if (commandOrigins_.size() >= 256) {
        auto oldest = std::min_element(
            commandOrigins_.begin(), commandOrigins_.end(),
            [](const auto &a, const auto &b) { return a.second.started < b.second.started; });
        finishChannelQuery(oldest->first, "Channel query retired");
        commandOrigins_.erase(oldest);
    }
    const auto id = (channelQuery == "directory" ? "channel-directory-"
                     : channelQuery.empty()      ? "command-"
                                                 : "channel-snapshot-") + localId();
    const auto wire = irc::parse(line, irc::incomingCoreLimit);
    const string target =
        wire && wire->command == "WHOIS" && !wire->params.empty() ? wire->params.back() : string{};
    const auto generation = model.networks[b.server].sessionGeneration;
    commandOrigins_.emplace(id, CommandOrigin{b.server, b.id, model.now, target, generation});
    if (!channelQuery.empty()) {
        auto &origin = commandOrigins_.at(id);
        origin.channelQuery = channelQuery;
        origin.channelTarget = channelTarget;
        origin.listMode = listMode;
        if (channelQuery == "directory") {
            model.channelDirectory.request = id;
        } else {
            auto &tools = model.channelTools;
            if (channelQuery == "modes") {
                tools.modesRequest = id;
                tools.modesLoading = true;
                tools.modesError.clear();
            } else {
                auto &list = tools.lists[channelListIndex(channelQuery.front())];
                list.request = id;
                list.loading = true;
                list.error.clear();
            }
            ++tools.revision;
        }
    }
    if (!target.empty())
        openWhoisProfile(b, target, id, true);
    try {
        c->command(line, {}, id);
        if (wire && wire->command == "AWAY") {
            if (!wire->params.empty() && !wire->params.front().empty())
                away_.insert_or_assign(b.server, AwayState::Manual);
            else if (desktopIdle_)
                away_.insert_or_assign(b.server, AwayState::ManualBack);
            else
                away_.erase(b.server);
        }
    } catch (...) {
        finishChannelQuery(id, "Unable to send channel query");
        commandOrigins_.erase(id);
        if (model.whoisProfile.requestId == id)
            finishWhois("Unable to send WHOIS request");
        throw;
    }
}
void Application::finishChannelQuery(const string &id, const string &error) {
    auto &tools = model.channelTools;
    if (id == tools.modesRequest && tools.modesLoading) {
        tools.modesLoading = false;
        tools.modesError = error;
        ++tools.revision;
    }
    for (auto &list : tools.lists)
        if (id == list.request && list.loading) {
            list.loading = false;
            list.error = error;
            ++tools.revision;
        }
    auto &directory = model.channelDirectory;
    if (id == directory.request && directory.loading) {
        directory.loading = false;
        directory.error = error;
    }
}
void Application::invalidateChannelTools(const string &error) {
    auto &tools = model.channelTools;
    finishChannelQuery(tools.modesRequest, error);
    tools.modesKnown = false;
    tools.modes.clear();
    tools.lists = {};
    ++tools.revision;
}
void Application::invalidateChannelDirectory(const string &server) {
    auto &directory = model.channelDirectory;
    if (directory.server != server)
        return;
    finishChannelQuery(directory.request, "Connection changed before LIST completed");
    directory.entries.reset();
    directory.truncated = false;
    directory.error = "Connection changed; reopen the channel directory to search again.";
}
void Application::openChannelDirectory(const Buffer &b, const string &arguments) {
    auto &directory = model.channelDirectory;
    const auto &network = model.networks[b.server];
    if (directory.loading && directory.server == b.server &&
        directory.sessionGeneration == network.sessionGeneration &&
        (directory.arguments == arguments || !network.caps.contains("labeled-response"))) {
        directory.open = true;
        return;
    }
    if (directory.loading)
        commandOrigins_.erase(directory.request);
    directory = {};
    directory.open = true;
    directory.server = b.server;
    directory.arguments = arguments;
    directory.sessionGeneration = network.sessionGeneration;
    if (!client(b.server) || network.state != "Ready") {
        directory.error = "Connect to this network before requesting its channel directory.";
        directory.request = localId();
        return;
    }
    directory.loading = true;
    enqueueCommand(buffer(b.server, "*server*", "server"),
                   arguments.empty() ? "LIST" : "LIST " + arguments, "directory");
}
void Application::updateChannelDirectory(const Event &e, CommandOrigin &origin) {
    auto &directory = model.channelDirectory;
    const auto id = tag(e, "command-id");
    if (!directory.loading || directory.request != id ||
        directory.sessionGeneration != origin.sessionGeneration || directory.server != e.server)
        return;
    const auto code = tag(e, "command");
    if (const auto error = commandQueryError(e, code, "Server refused LIST"); !error.empty()) {
        finishChannelQuery(id, error);
        return;
    }
    if (code == "322") {
        auto &entries = origin.directoryEntries;
        const auto &network = model.networks.at(e.server);
        if (flag(e, "directory-truncated") || entries.size() >= channelDirectoryLimit) {
            origin.directoryTruncated = true;
        } else if (e.params.size() >= 3 && channelDirectoryName(network, e.params[1])) {
            const auto &count = e.params[2];
            unsigned users = 0;
            const auto [end, error] = std::from_chars(count.data(), count.data() + count.size(), users);
            if (error == std::errc{} && end == count.data() + count.size()) {
                auto topic = e.params.size() > 3 ? e.params[3].substr(0, 1024) : string{};
                std::replace_if(topic.begin(), topic.end(),
                                [](unsigned char c) { return c < ' ' || c == 127; }, ' ');
                entries.push_back({e.params[1], std::move(topic), users});
            }
        }
    } else if (code == "323" && !e.params.empty()) {
        directory.entries =
            std::make_shared<const vector<ChannelDirectoryEntry>>(std::move(origin.directoryEntries));
        directory.truncated = origin.directoryTruncated;
        finishChannelQuery(id, {});
        return;
    }
    if (flag(e, "command-complete"))
        finishChannelQuery(id, "Server did not return a complete channel directory.");
}
void Application::updateChannelQuery(const Event &e, CommandOrigin &origin) {
    auto &tools = model.channelTools;
    const auto id = tag(e, "command-id");
    const bool modes = origin.channelQuery == "modes";
    const auto index = modes ? channelListKinds.size() : channelListIndex(origin.channelQuery.front());
    auto *list = modes ? nullptr : &tools.lists[index];
    if (tools.server != e.server || tools.sessionGeneration != origin.sessionGeneration ||
        id != (modes ? tools.modesRequest : list->request) ||
        !(modes ? tools.modesLoading : list->loading))
        return;
    const auto source = findBuffer(tools.buffer);
    if (!source || !source->joined || source->server != e.server ||
        fold(e.server, source->target) != fold(e.server, origin.channelTarget)) {
        finishChannelQuery(id, "Channel query source is no longer joined");
        return;
    }
    const auto code = tag(e, "command");
    if (const auto error = commandQueryError(e, code, "Channel query failed"); !error.empty()) {
        finishChannelQuery(id, error);
        return;
    }
    const bool matching =
        e.params.size() >= 2 && fold(e.server, e.params[1]) == fold(e.server, origin.channelTarget);
    const auto maskIndex = !modes && channelListKinds[index].key == 'q' ? 3u : 2u;
    const bool listReply = !modes && matching &&
                           (maskIndex == 2 || (e.params.size() >= 3 && e.params[2] == "q")) &&
                           channelListMode(model.networks.at(e.server), channelListKinds[index].key) ==
                               origin.listMode;
    if (!tools.open && ((matching && modes && code == "324") ||
                        (listReply && code == channelListKinds[index].end) ||
                        flag(e, "command-complete"))) {
        finishChannelQuery(id, "Channel tools closed before snapshot completed");
        return;
    }
    if (modes && code == "324" && matching && e.params.size() >= 3 && tools.modesLoading) {
        map<char, string> snapshot;
        bool adding = true;
        size_t parameter = 3;
        const auto &network = model.networks.at(e.server);
        for (const char mode : e.params[2]) {
            if (mode == '+' || mode == '-') {
                adding = mode == '+';
                continue;
            }
            const auto group = channelModeGroup(network, mode);
            const bool argument = channelStatusSupported(network, mode) || group == 0 ||
                                  group == 1 || (adding && group == 2);
            string value;
            if (argument) {
                if (parameter >= e.params.size()) {
                    finishChannelQuery(id, "Incomplete channel mode snapshot");
                    return;
                }
                if (mode != 'k')
                    value = e.params[parameter];
                ++parameter;
            }
            if (adding && group > 0)
                snapshot[mode] = std::move(value);
        }
        tools.modes = std::move(snapshot);
        tools.modesKnown = true;
        finishChannelQuery(id, {});
    } else if (listReply && code == channelListKinds[index].row && e.params.size() > maskIndex) {
        const auto &mask = e.params[maskIndex];
        if (!channelMaskToken(mask) || origin.removedMasks.contains(mask) ||
            origin.masks.contains(mask)) {
            if (flag(e, "command-complete"))
                finishChannelQuery(id, "Server did not return a complete channel snapshot");
            return;
        }
        if (origin.masks.size() + origin.removedMasks.size() >= channelListLimit) {
            finishChannelQuery(id, "Server list exceeds display limit");
            return;
        }
        ChannelMask entry{{}, e.params.size() > maskIndex + 1
                                  ? e.params[maskIndex + 1].substr(0, 512)
                                  : ""};
        if (e.params.size() > maskIndex + 2) {
            const auto &value = e.params[maskIndex + 2];
            const auto [end, error] =
                std::from_chars(value.data(), value.data() + value.size(), entry.timestamp);
            if (error != std::errc{} || end != value.data() + value.size() || entry.timestamp < 0)
                entry.timestamp = 0;
        }
        origin.masks.emplace(mask, std::move(entry));
    } else if (listReply && code == channelListKinds[index].end) {
        vector<ChannelMask> entries;
        entries.reserve(origin.masks.size());
        while (!origin.masks.empty()) {
            auto node = origin.masks.extract(origin.masks.begin());
            node.mapped().mask = std::move(node.key());
            entries.push_back(std::move(node.mapped()));
        }
        list->entries = std::move(entries);
        list->known = true;
        finishChannelQuery(id, {});
    }
    if (flag(e, "command-complete") && (modes ? tools.modesLoading : list->loading))
        finishChannelQuery(id, "Server did not return a complete channel snapshot");
}
bool Application::commandResponse(const Event &e) {
    const bool whois = tag(e, "command-name") == "WHOIS" || whoisNumeric(tag(e, "command"));
    const auto id = tag(e, "command-id");
    const bool privateQuery = id.starts_with("channel-directory-") ||
                              id.starts_with("channel-snapshot-");
    if (id.empty())
        return whois;
    auto found = commandOrigins_.find(id);
    if (found == commandOrigins_.end())
        return whois || privateQuery;
    const auto &origin = found->second;
    // A wrong-server event cannot consume the genuine route.
    if (origin.server != e.server)
        return whois || !origin.whoisTarget.empty() || privateQuery;
    const bool valid = model.now - origin.started < 120 &&
                       origin.sessionGeneration == model.networks[e.server].sessionGeneration;
    auto b = valid ? findBuffer(origin.buffer) : nullptr;
    if (!origin.channelQuery.empty()) {
        if (!valid || !b || b->server != e.server)
            finishChannelQuery(id, "Channel query source changed");
        else if (origin.channelQuery == "directory")
            updateChannelDirectory(e, found->second);
        else
            updateChannelQuery(e, found->second);
        if (flag(e, "command-complete") || !valid)
            commandOrigins_.erase(found);
        return true;
    }
    if (!origin.whoisTarget.empty()) {
        if (valid && b && b->server == e.server)
            updateWhois(e, origin);
        if (flag(e, "command-complete") || !valid)
            commandOrigins_.erase(found);
        return true;
    }
    if (flag(e, "command-complete") || !valid)
        commandOrigins_.erase(found);
    if (!valid || !b || b->server != e.server)
        return false;
    const bool secretSnapshot = tag(e, "command") == "324" &&
                                (e.params.size() < 3 || e.params[2].find('k') != string::npos);
    string text = secretSnapshot ? eventBody(e) : tag(e, "command-response");
    if (text.empty() && e.type == "error")
        text = e.text;
    const bool hasOutput = !text.empty();
    if (!text.empty()) {
        Message m;
        m.id = localId();
        m.nick = e.nick.empty() ? "Server" : e.nick;
        m.text = std::move(text);
        m.time = e.time;
        m.timestamp = e.timestamp > 0 ? e.timestamp : epoch();
        m.arrival = model.now;
        m.presence = true;
        insert(*b, std::move(m));
    }
    return hasOutput || tag(e, "kind") == "command-complete";
}
void Application::finishWhois(const string &error) {
    auto &profile = model.whoisProfile;
    if (!profile.loading)
        return;
    profile.loading = false;
    profile.error = error;
    if (profile.error.empty() && profile.records.empty())
        profile.error = "No profile information returned";
    ++profile.revision;
}
void Application::updateWhois(const Event &e, const CommandOrigin &origin) {
    auto &profile = model.whoisProfile;
    if (profile.requestId != tag(e, "command-id") || profile.server != e.server ||
        profile.sessionGeneration != origin.sessionGeneration)
        return;
    if (!profile.open) {
        if (flag(e, "command-complete"))
            profile.loading = false;
        return;
    }
    const auto command = tag(e, "command");
    const bool failed = e.type == "error" || command == "FAIL" || !tag(e, "error").empty() ||
                        command == "401" || command == "402" || command == "421" ||
                        command == "461" || command == "263" ||
                        (command.size() == 3 && (command[0] == '4' || command[0] == '5'));
    if (failed) {
        string reason = tag(e, "error");
        if (reason.empty() && !e.params.empty())
            reason = e.params.back();
        if (reason.empty())
            reason = e.text;
        finishWhois(reason.empty() ? "WHOIS request failed" : reason.substr(0, 4096));
        return;
    }
    const size_t minimum = command == "311" ? 6 : command == "312" ? 4 : 3;
    if (whoisNumeric(command) && command != "318" && e.params.size() >= minimum &&
        irc::validNickname(e.params[1])) {
        const auto &nick = e.params[1];
        const bool many = origin.whoisTarget.find_first_of(",*?") != string::npos;
        const bool matching = fold(e.server, nick) == fold(e.server, origin.whoisTarget);
        if (matching || many) {
            auto record =
                std::find_if(profile.records.begin(), profile.records.end(), [&](const auto &item) {
                    return fold(e.server, item.nick) == fold(e.server, nick);
                });
            if (record == profile.records.end() && profile.records.size() < 32) {
                profile.records.push_back({});
                record = std::prev(profile.records.end());
                record->nick = nick;
            }
            if (record != profile.records.end()) {
                const auto field = [&](size_t index) {
                    return index < e.params.size() ? e.params[index].substr(0, 4096) : string{};
                };
                if (command == "311" && e.params.size() >= 6) {
                    record->nick = nick;
                    record->username = field(2);
                    record->host = field(3);
                    record->realName = field(5);
                } else if (command == "312" && e.params.size() >= 4) {
                    record->server = field(2);
                    record->serverInfo = field(3);
                } else if (command == "301" && e.params.size() >= 3) {
                    record->away = field(2);
                } else if (command == "330" && e.params.size() >= 3) {
                    record->account = field(2);
                } else if (command == "319" && e.params.size() >= 3) {
                    if (!record->channels.empty() && record->channels.size() < 16384)
                        record->channels += ' ';
                    record->channels += field(2).substr(0, 16384 - record->channels.size());
                } else if (command == "317" && e.params.size() >= 3) {
                    const auto number = [&](size_t index) {
                        if (index >= e.params.size())
                            return string{};
                        const auto &text = e.params[index];
                        uint64_t value = 0;
                        const auto parsed =
                            std::from_chars(text.data(), text.data() + text.size(), value);
                        return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size()
                                   ? std::to_string(value)
                                   : string{};
                    };
                    record->idle = number(2);
                    record->signon = number(3);
                } else if (command != "311" && command != "312" && command != "317" &&
                           command != "319" && command != "330" && command != "301" &&
                           e.params.size() >= 3 && record->details.size() < 32) {
                    string detail = command + ":";
                    for (size_t i = 2; i < e.params.size() && detail.size() < 4096; ++i)
                        detail += " " + field(i).substr(0, 4096 - detail.size() - 1);
                    if (std::find(record->details.begin(), record->details.end(), detail) ==
                        record->details.end())
                        record->details.push_back(std::move(detail));
                }
                ++profile.revision;
            }
        }
    }
    if (flag(e, "command-complete"))
        finishWhois({});
}
void Application::command(Buffer &b, const string &input, std::optional<SendHandoff> handoff,
                          const string &submission) {
    std::string_view formattedBody = input;
    if (formattedBody.starts_with('/'))
        formattedBody.remove_prefix(1);
    const auto formatCommand = commandWord(formattedBody);
    const bool format = commandEqual(formatCommand, "format");
    if (format || commandEqual(formatCommand, "plain")) {
        if (input.find('\0') != string::npos || input.find('\r') != string::npos ||
            formattedBody.find_first_not_of(" \t\n") == formattedBody.npos ||
            (b.kind != "channel" && b.kind != "query")) {
            restoreDraft(b, input, true);
            report("Usage: /" + lower(string(formatCommand)) + " message (in a conversation)",
                   b.server, b.id);
            return;
        }
        send(b, string(formattedBody), {}, false, b.id, {},
             format ? TypedFormatting::All : TypedFormatting::Off, input, handoff, submission);
        return;
    }
    if (unsafeLine(input)) {
        restoreDraft(b, input, true);
        report("Commands cannot contain NUL or line breaks", b.server, b.id);
        return;
    }
    auto [name, args] = word(input.starts_with('/') ? input.substr(1) : input);
    name = upper(name);
    if (const auto localGame = localGameCommand(name); !localGame.empty()) {
        report(localGame == "doom" ? "Play from the composer of an IRC channel or direct message"
                                   : "Play from the composer of an open channel",
               b.server, b.id);
        return;
    }
    if (name == "DCC") {
        dccCommand(b, args);
        return;
    }
    const auto required = missingCommandArguments(
        input, b.kind, channelTypes_.contains(b.server) ? channelTypes_.at(b.server) : "#&+!");
    const auto info =
        std::find_if(commandCatalog.begin(), commandCatalog.end(),
                     [&](const auto &entry) { return commandEqual(name, entry.name); });
    if (!required.empty() && info != commandCatalog.end() && info->client) {
        if (name == "ME")
            restoreDraft(b, input, true);
        report("Usage: /" + string(info->name) + " " + string(info->usage), b.server, b.id);
        return;
    }
    auto c = client(b.server);
    if (name == "CONNECT") {
        action({"connect", b.id, args.empty() ? b.server : args, {}});
        return;
    }
    if (name == "DISCONNECT") {
        action({"disconnect", {}, b.server, {}});
        return;
    }
    if (name == "CLEAR") {
        clear(&b);
        return;
    }
    if (name == "MESSAGESTYLE") {
        const auto style = lower(args);
        if ((b.kind != "channel" && b.kind != "query") ||
            (!style.empty() && style != "default" && style != "irc" && style != "bubbles" &&
             style != "stacked")) {
            report("Usage: /messagestyle [default|bubbles|irc|stacked] (in a conversation)",
                   b.server, b.id);
            return;
        }
        auto &layouts = model.settings.messageLayouts;
        const auto current = layouts.find(b.id);
        const auto layout = current == layouts.end() ? defaultMessageLayout(model.settings, b)
                                                     : current->second;
        if (style == "default")
            layouts.erase(b.id);
        else if (style == "stacked")
            layouts[b.id] = MessageLayout::Stacked;
        else if (style == "irc" || (style.empty() && layout == MessageLayout::Bubbles))
            layouts[b.id] = MessageLayout::Irc;
        else
            layouts[b.id] = MessageLayout::Bubbles;
        save();
        return;
    }
    if (name == "QUIT") {
        invalidateDcc({});
        model.quit = true;
        for (auto &[server, connection] : clients_)
            try {
                connection->command("QUIT :" + (args.empty() ? "Leaving BlastIRC" : args));
            } catch (const std::exception &error) {
                report(error.what(), server, b.id);
            }
        return;
    }
    if (name == "ME") {
        if (args.empty() || (b.kind != "channel" && b.kind != "query")) {
            restoreDraft(b, input, true);
            report("Usage: /me action (in a conversation)", b.server, b.id);
            return;
        }
        send(b, args, {}, true, b.id, {}, {}, {}, handoff, submission);
        return;
    }
    if (name == "MSG" || name == "QUERY") {
        auto [target, text] = word(args);
        if (target.empty()) {
            report("Usage: /" + lower(name) + " nick [message]", b.server, b.id);
            return;
        }
        auto &query = buffer(b.server, target);
        model.activeBuffer = query.id;
        requestHistory(query, "", true);
        if (!text.empty())
            send(query, text, {}, false, b.id, {}, {}, {},
                 query.id == b.id ? handoff : std::nullopt, submission);
        return;
    }
    if (!c) {
        report("Not connected to " + string(serverDisplayName(model, b.server)), b.server, b.id);
        return;
    }
    if (name == "BOUNCER") {
        auto [id, rest] = word(args);
        if (upper(id) == "BIND") {
            auto parts = word(rest);
            id = parts.first;
            rest = parts.second;
        }
        if (id.empty() || !rest.empty()) {
            report("Usage: /bouncer network-id", b.server, b.id);
            return;
        }
        string parent = b.server;
        for (const auto &s : model.servers)
            if (s.name == b.server && !s.sojuParent.empty())
                parent = s.sojuParent;
        auto root = model.networks.find(parent);
        if (root == model.networks.end() || !root->second.sojuNetworks.contains(id)) {
            report("Select a discovered network from its Soju account", b.server, b.id);
            return;
        }
        synchronizeSoju(parent);
        for (const auto &s : model.servers)
            if (s.sojuParent == parent && s.sojuNetworkId == id) {
                model.activeBuffer = buffer(s.name, "*server*", "server").id;
                break;
            }
        return;
    }
    if (name == "LIST") {
        openChannelDirectory(b, args);
        return;
    }
    if (name == "JOIN") {
        auto [targets, keys] = word(args);
        if (targets.empty()) {
            report("Usage: /join #channel[,#channel] [keys]", b.server, b.id);
            return;
        }
        for (const auto &target : commaWords(targets)) {
            auto &joined = buffer(b.server, target);
            model.activeBuffer = joined.id;
            for (auto &s : model.servers)
                if (s.name == b.server &&
                    std::none_of(s.channels.begin(), s.channels.end(), [&](const auto &value) {
                        return fold(b.server, value) == fold(b.server, target);
                    }))
                    s.channels.push_back(target);
        }
        enqueueCommand(b, "JOIN " + args);
        return;
    }
    if (name == "PART") {
        auto [target, reason] = word(args);
        if (!channel(b.server, target)) {
            reason = args;
            target = b.kind == "channel" ? b.target : "";
        }
        if (target.empty()) {
            report("Usage: /part #channel [reason]", b.server, b.id);
            return;
        }
        const auto targets = commaWords(target);
        for (auto &send : waitingSends_)
            if (const auto *room = findBuffer(send.buffer);
                room && room->server == b.server &&
                std::ranges::any_of(targets, [&](const auto &part) {
                    return fold(b.server, send.target) == fold(b.server, part);
                }))
                send.deadline = model.now;
        for (auto &s : model.servers)
            if (s.name == b.server)
                std::erase_if(s.channels, [&](const auto &value) {
                    return std::any_of(targets.begin(), targets.end(), [&](const auto &part) {
                        return fold(b.server, value) == fold(b.server, part);
                    });
                });
        enqueueCommand(b, "PART " + target + (reason.empty() ? "" : " :" + reason));
        return;
    }
    const bool statusCommand = name == "OP" || name == "DEOP" || name == "HALFOP" ||
                               name == "DEHALFOP" || name == "VOICE" || name == "DEVOICE";
    if (statusCommand || name == "REQUESTOP" || name == "CHANNELTOOLS" || name == "BAN" ||
        name == "UNBAN" || name == "QUIET" || name == "UNQUIET" || name == "KICKBAN" ||
        name == "INVITE") {
        auto [first, rest] = word(args);
        string target = b.kind == "channel" ? b.target : "";
        if (channel(b.server, first)) {
            target = first;
            args = rest;
        } else if (name == "INVITE") {
            const auto [explicitChannel, remaining] = word(rest);
            if (channel(b.server, explicitChannel) && remaining.empty()) {
                target = explicitChannel;
                args = first;
            }
        }
        const auto fail = [&](const string &reason) { report(reason, b.server, b.id); };
        if (!channel(b.server, target) || target.find_first_of(", \t:") != string::npos) {
            fail("Select one channel or specify an explicit #channel");
            return;
        }
        auto &network = model.networks[b.server];
        auto source =
            std::find_if(model.buffers.begin(), model.buffers.end(), [&](const auto &item) {
                return item.second.server == b.server && item.second.kind == "channel" &&
                       fold(b.server, item.second.target) == fold(b.server, target);
            });
        if (network.state != "Ready" || source == model.buffers.end() || !source->second.joined) {
            fail("Channel commands require a live joined channel");
            return;
        }
        auto [value, extra] = word(args);
        const auto member = [&](const string &nick) {
            return std::find_if(source->second.nicks.begin(), source->second.nicks.end(),
                                [&](const auto &item) {
                                    return fold(b.server, item.name) == fold(b.server, nick);
                                });
        };
        const auto maskValid = [](const string &mask) {
            return !mask.empty() && mask.front() != ':' &&
                   mask.find_first_of(" ,\t") == string::npos;
        };
        if (name == "CHANNELTOOLS") {
            if (!value.empty()) {
                fail("Usage: /channeltools [#channel]");
                return;
            }
            action({"channel-tools-open", source->second.id, {}, {}});
            return;
        }
        if (statusCommand || name == "REQUESTOP") {
            const char mode = name == "HALFOP" || name == "DEHALFOP" ? 'h'
                              : name == "VOICE" || name == "DEVOICE" ? 'v'
                                                                     : 'o';
            if (!extra.empty() || !channelStatusSupported(network, mode)) {
                fail("Unsupported status or extra arguments");
                return;
            }
            const auto nick = name == "REQUESTOP" || value.empty() ? network.nick : value;
            const bool own = fold(b.server, nick) == fold(b.server, network.nick);
            if (!irc::validNickname(nick) || (!own && member(nick) == source->second.nicks.end())) {
                fail("Nickname must be a current channel member");
                return;
            }
            const auto self = member(network.nick);
            const bool request =
                name == "REQUESTOP" ||
                (name == "OP" && fold(b.server, nick) == fold(b.server, network.nick) &&
                 (self == source->second.nicks.end() || !channelHasPrivilege(network, *self, 'o')));
            if (request) {
                const auto service = name == "REQUESTOP" && !value.empty() ? value : "ChanServ";
                if (!irc::validNickname(service)) {
                    fail("Service must be one valid nickname");
                    return;
                }
                enqueueCommand(b, "PRIVMSG " + string(service) + " :OP " + target + " " +
                                      network.nick);
                fail("Operator request sent to " + string(service) +
                     "; awaiting server authorization");
            } else {
                const bool adding = name == "OP" || name == "HALFOP" || name == "VOICE";
                enqueueCommand(b, "MODE " + target + (adding ? " +" : " -") + mode + " " + nick);
            }
            return;
        }
        if (name == "INVITE" || name == "KICKBAN") {
            if (!irc::validNickname(value) || (name == "INVITE" && !extra.empty()) ||
                (name == "KICKBAN" && member(value) == source->second.nicks.end())) {
                fail("Specify one valid nickname (kick target must still be a member)");
                return;
            }
            if (name == "INVITE") {
                enqueueCommand(b, "INVITE " + value + " " + target);
                return;
            }
            const auto [mask, reason] = word(extra);
            if (!maskValid(mask) || channelModeGroup(network, 'b') != 0) {
                fail("Usage: /kickban [#channel] nick explicit-mask [reason]");
                return;
            }
            enqueueCommand(b, "MODE " + target + " +b " + mask);
            enqueueCommand(b,
                           "KICK " + target + " " + value + (reason.empty() ? "" : " :" + reason));
            fail("Ban and kick requests sent separately; the server may reject either");
            return;
        }
        const bool quiet = name == "QUIET" || name == "UNQUIET";
        const char mode = quiet ? 'q' : 'b';
        if (!channelListMode(network, mode)) {
            fail("This server does not advertise that list mode");
            return;
        }
        if (name == "BAN" && value.empty()) {
            const auto &tools = model.channelTools;
            const bool panel = tools.open && tools.buffer == source->first &&
                               tools.sessionGeneration == network.sessionGeneration;
            if (!panel || !tools.lists[0].loading)
                enqueueCommand(b, "MODE " + target + " +b", panel ? "b" : "", target, 'b');
            return;
        }
        if (!maskValid(value) || !extra.empty()) {
            fail("Specify one explicit mask; no hostmask is inferred");
            return;
        }
        const bool adding = name == "BAN" || name == "QUIET";
        enqueueCommand(b, "MODE " + target + (adding ? " +" : " -") + mode + " " + value);
        return;
    }
    if (name == "KICK") {
        auto [first, rest] = word(args);
        string target = b.target, victim = first, reason = rest;
        if (channel(b.server, first)) {
            target = first;
            auto parts = word(rest);
            victim = parts.first;
            reason = parts.second;
        }
        if (!channel(b.server, target) || target.find_first_of(", \t:") != string::npos ||
            !irc::validNickname(victim)) {
            report("Usage: /kick [#channel] nick [reason]", b.server, b.id);
            return;
        }
        enqueueCommand(b, "KICK " + target + " " + victim + (reason.empty() ? "" : " :" + reason));
        return;
    }
    if (name == "NICK") {
        auto [nick, rest] = word(args);
        if (nick.empty() || !rest.empty()) {
            report("Usage: /nick newnick", b.server, b.id);
            return;
        }
        enqueueCommand(b, "NICK " + nick);
        return;
    }
    if (name == "AWAY") {
        enqueueCommand(b, args.empty() ? "AWAY" : "AWAY :" + args);
        return;
    }
    if (name == "WHOIS") {
        auto target = args.empty() ? (b.kind == "query" ? b.target : "") : args;
        if (target.empty()) {
            report("Usage: /whois nick", b.server, b.id);
            return;
        }
        enqueueCommand(b, "WHOIS " + target);
        return;
    }
    if (name == "SEARCH") {
        const auto [target, query] = word(args);
        if (target.empty() || query.empty() || target.size() > 512 || args.size() > 4096 ||
            target.front() == ':' || target.find_first_of(", \t") != string::npos) {
            report("Usage: /search target query", b.server, b.id);
            return;
        }
        auto &source = buffer(b.server, target);
        action({"search", source.id, query, {}});
        return;
    }
    if (name == "RAW" || name == "QUOTE") {
        if (!args.empty())
            enqueueCommand(b, args);
        return;
    }
    if (!name.empty())
        enqueueCommand(b, name + (args.empty() ? "" : " " + args));
}
void Application::setupConnection(const Action &a) {
    if (a.requestId != model.settingsSaveRequest)
        return;
    auto setup = std::exchange(model.connectionSetup, std::nullopt);
    auto &result = model.settingsSaveResult;
    try {
        if (!savingAllowed_ || localResetInProgress_)
            throw std::runtime_error("Configuration cannot be written. Check the configuration and "
                                     "restart BlastIRC.");
        Model profiles;
        profiles.identities = model.identities;
        profiles.servers = model.servers;
        if (a.type == "setup-connect") {
            if (!setup)
                throw std::runtime_error("No connection details were submitted.");
            if (std::any_of(profiles.servers.begin(), profiles.servers.end(),
                            [&](const auto &server) { return server.name == setup->server.name; }))
                throw std::runtime_error("Choose a name that is not already used by a connection.");
            if (setup->identity)
                profiles.identities.push_back(std::move(*setup->identity));
            profiles.servers.push_back(std::move(setup->server));
            if (const auto error = validateServerProfile(profiles, profiles.servers.size() - 1);
                !error.empty())
                throw std::runtime_error(error);
            if (a.extra == "irc-link")
                checkLinkedCertificate(model, profiles.servers.back());
        }
        storage_.saveProfiles(profiles);
        model.identities = std::move(profiles.identities);
        model.servers = std::move(profiles.servers);
        rememberProfilePublication();
        model.firstRun = false;
    } catch (const std::exception &error) {
        result = {a.requestId, false, error.what()};
        return;
    }
    result = {a.requestId, true, {}};
    if (a.type == "setup-connect") {
        model.onboardingNetwork = model.servers.back().name;
        model.activeBuffer = buffer(model.onboardingNetwork, "*server*", "server").id;
        connect(model.onboardingNetwork);
        if (a.extra == "irc-link" && !model.servers.back().channels.empty()) {
            model.activeBuffer =
                buffer(model.onboardingNetwork, model.servers.back().channels.front(), "channel").id;
            model.onboardingNetwork.clear();
        }
    }
}

void Application::firstJoin(const Action &a) {
    const auto network = model.networks.find(a.buffer);
    auto *connection = client(a.buffer);
    if (network == model.networks.end() || network->second.state != "Ready" || !connection)
        return;
    auto &n = network->second;
    if (!n.firstChannel.empty())
        return;
    if (a.text.size() < 2 || a.text.size() > 505 || !channel(a.buffer, a.text) ||
        std::ranges::any_of(a.text,
                            [](unsigned char c) { return c <= 32 || c == ',' || c == 127; })) {
        n.firstChannelError = "Enter one channel name, for example #channel.";
        return;
    }
    const auto id = a.buffer + "/" + fold(a.buffer, a.text);
    if (const auto b = model.buffers.find(id); b != model.buffers.end() && b->second.joined) {
        model.activeBuffer = id;
        model.onboardingNetwork.clear();
        return;
    }
    try {
        connection->command("JOIN " + a.text);
        n.firstChannelError.clear();
        n.firstChannel = a.text;
        n.firstChannelStarted = model.now;
    } catch (const std::exception &error) {
        n.firstChannelError = error.what();
    }
}

void Application::clearLoaded(Buffer &b, bool preserveRecovery) {
    auto removed = b.messages.size();
    if (preserveRecovery)
        removed = std::erase_if(b.messages, [](const Message &m) {
            return !m.own ||
                   (!m.pending && !localOutboxDraft(m) && m.sendStatus != SendStatus::Queued &&
                    m.sendStatus != SendStatus::Unknown);
        });
    else
        b.messages.clear();
    if (b.kind != "search" && b.kind != "mentions" && b.kind != "summary")
        messageCount_ -= removed;
    if (removed)
        reviseMessages(b);
    b.sourceMessageIndex.clear();
    b.historyState = {};
    b.chatReplaySequences.clear();
    b.replayChatKeys.clear();
    b.lastChatTimestamp = b.lastChatSequence = 0;
    b.lastChatTime.clear();
    b.lastChatId.clear();
    b.unread = 0;
    b.readMarker.clear();
    b.readKey.reset();
}

void Application::clearLocalData(const Action &a) {
    if (a.requestId && a.requestId != model.settingsSaveRequest)
        return;
    const auto finish = [&](bool success, string error = {}) {
        if (a.requestId)
            model.settingsSaveResult = {a.requestId, success, std::move(error)};
        else if (!success)
            model.status = std::move(error);
    };
    try {
        const std::string_view scope = a.text;
        if ((!savingAllowed_ || localResetInProgress_) && scope != "cache" &&
            !(localResetInProgress_ && scope == "all"))
            throw std::runtime_error("Local data cannot be changed while configuration saving is "
                                     "blocked. Check the configuration and restart BlastIRC.");
        if (scope == "history" || scope == "logs" || scope == "drafts")
            drainClients(EventClock::time_point::max());
        if (scope == "connections" || scope == "all") {
            if (scope == "all")
                storage_.preflightLocalReset();
            invalidateDcc({});
            dccTasks_.clear();
            model.dcc.transfers.clear();
            while (!clients_.empty())
                disconnect(clients_.begin()->first);
            if (scope == "all") {
                localResetInProgress_ = true;
                ++model.chatSummaryResetRevision;
                storage_.clearLocalData(LocalData::All);
                model.actions.clear();
                model.quit = true;
                finish(true);
                return;
            }
            storage_.clearLocalData(LocalData::Connections);
            model.servers.clear();
            model.identities.clear();
            model.networks.clear();
            model.onboardingNetwork.clear();
            model.connectionSetup.reset();
            model.firstRun = true;
            sojuSuspended_.clear();
            sojuRetired_.clear();
        } else if (scope == "history" || scope == "logs") {
            const bool logs = scope == "logs";
            storage_.clearLocalData(logs ? LocalData::ServerLogs : LocalData::ChatHistory);
            cancelSearchJump();
            searchRequests_.clear();
            if (!logs) {
                ++model.chatSummaryResetRevision;
                for (auto &[server, network] : model.networks) {
                    network.automaticHistoryPaused = true;
                    cancelHistorySession(server);
                }
                presenceGroups_.clear();
                activity_.clear();
                ++mentionsLiveRevision_;
            }
            for (auto &[id, b] : model.buffers)
                if (b.kind == "search" || (b.kind == "server") == logs) {
                    if (logs && b.kind == "search") {
                        const auto source = model.buffers.find(b.searchSource);
                        if (source == model.buffers.end() || source->second.kind != "server")
                            continue;
                    }
                    cancelHistory(b);
                    unsavedSources_.erase(id);
                    clearLoaded(b, !logs && (b.kind == "channel" || b.kind == "query"));
                }
            model.pendingSourceJump.buffer.clear();
            model.pendingSourceJump.message.clear();
            ++model.pendingSourceJump.revision;
        } else if (scope == "drafts") {
            storage_.clearLocalData(LocalData::Drafts);
            for (const auto &[label, queued] : queuedSends_)
                failedSubmissions_[label] = model.now;
            queuedSends_.clear();
            waitingSends_.clear();
            pending_.clear();
            for (auto &[id, b] : model.buffers) {
                b.draft.clear();
                const auto removed = std::erase_if(b.messages, [&](const Message &m) {
                    if (!m.own ||
                        (!m.pending && m.sendStatus != SendStatus::Queued &&
                         m.sendStatus != SendStatus::Unknown && m.sendStatus != SendStatus::Failed))
                        return false;
                    if (!m.label.empty())
                        failedSubmissions_[string(submissionRoot(m.label))] = model.now;
                    return true;
                });
                if (removed) {
                    if (b.kind != "search" && b.kind != "mentions" && b.kind != "summary")
                        messageCount_ -= removed;
                    reviseMessages(b);
                }
            }
            ++model.draftResetRevision;
        } else if (scope == "preferences") {
            auto defaults = defaultSettings();
            defaults.retentionDays = model.settings.retentionDays;
            defaults.maxMessages = model.settings.maxMessages;
            storage_.saveSettings(defaults);
            model.settings = std::move(defaults);
            ++model.preferencesResetRevision;
        } else if (scope == "cache") {
            for (auto &[id, b] : model.buffers)
                clearAvatar(b, false);
            clearAvatar(whoisAvatar_, false);
            ++model.cacheResetRevision;
        } else {
            throw std::runtime_error("Unknown local data category.");
        }
        finish(true);
    } catch (const std::exception &error) {
        finish(false, localResetInProgress_
                          ? string(error.what()) + " Some data may already be gone. Saving is "
                                                   "paused; retry Reset BlastIRC or restart."
                          : error.what());
    }
}

void Application::dispatchActions() {
    activeActions_.swap(model.actions);
    model.actions.clear();
    for (nextAction_ = 0; nextAction_ < activeActions_.size(); ++nextAction_) {
        if (localResetInProgress_ && model.quit)
            break;
        const auto &a = activeActions_[nextAction_];
        try {
            action(a);
        } catch (const std::exception &error) {
            auto b = findBuffer(a.buffer);
            report(error.what(), b ? b->server : "",
                   b && (a.type == "command" || a.type == "whois") ? b->id : "");
            if (b && a.type == "send")
                restoreDraft(*b, a.text, true);
        }
    }
    activeActions_.clear();
    nextAction_ = 0;
}
Buffer &Application::chatSummariesBuffer() {
    if (auto *existing = findBuffer(ChatSummariesBufferId))
        return *existing;
    auto archive = storage_.chatSummaries();
    reviseMessages(archive);
    return model.buffers.emplace(archive.id, std::move(archive)).first->second;
}

void Application::action(const Action &a) {
    if (a.type == "clear-local-data") {
        clearLocalData(a);
        return;
    }
    if (a.type == "chat-summary-history") {
        chatSummaryHistory(a);
        return;
    }
    if (localResetInProgress_)
        return;
    if (a.type == "show-chat-summaries") {
        try {
            auto &archive = chatSummariesBuffer();
            cancelSearchJump();
            model.activeBuffer = archive.id;
        } catch (const std::exception &error) {
            report("Could not open Chat Summaries: " + string(error.what()));
        }
        return;
    }
    if (a.type == "save-chat-summary") {
        if (a.requestId != model.chatSummaryResetRevision)
            return;
        try {
            if (!savingAllowed_)
                throw std::runtime_error("Fix the configuration and restart BlastIRC.");
            auto *archive = findBuffer(ChatSummariesBufferId);
            std::optional<Buffer> restored;
            if (!archive)
                archive = &restored.emplace(storage_.chatSummaries());
            archive->messages.push_back(storage_.saveChatSummary(a.buffer, a.extra, a.text, epoch()));
            if (restored) {
                reviseMessages(*archive);
                model.buffers.emplace(archive->id, std::move(*archive));
            }
        } catch (const std::exception &error) {
            report("Could not save chat summary: " + string(error.what()));
        }
        return;
    }
    if (a.type == "remember-insert-text") {
        if (!validInsertTextId(a.text))
            return;
        auto &recent = model.settings.recentInsertText;
        if (auto found = std::ranges::find(recent, a.text); found != recent.end()) {
            if (found == recent.begin())
                return;
            std::rotate(recent.begin(), found, found + 1);
        } else {
            if (recent.size() == recentInsertTextLimit)
                recent.pop_back();
            recent.insert(recent.begin(), a.text);
        }
        if (savingAllowed_)
            storage_.saveSettings(model.settings);
        return;
    }
    if (a.type == "desktop-idle") {
        if (desktopIdle_ != (a.text == "idle")) {
            desktopIdle_ = a.text == "idle";
            for (const auto &[server, client] : clients_)
                updateIdleAway(server);
        }
        return;
    }
    if (a.type == "open-irc-link") {
        openIrcLink(a);
        return;
    }
    if (a.type == "channel-directory-join" || a.type == "channel-directory-refresh") {
        const auto &directory = model.channelDirectory;
        const auto network = model.networks.find(a.buffer);
        if (!directory.open || directory.loading || directory.request != a.extra ||
            directory.server != a.buffer || network == model.networks.end() ||
            network->second.state != "Ready" ||
            directory.sessionGeneration != network->second.sessionGeneration || !client(a.buffer))
            return;
        auto &source = buffer(a.buffer, "*server*", "server");
        if (a.type == "channel-directory-refresh") {
            const auto arguments = directory.arguments;
            openChannelDirectory(source, arguments);
        } else if (directory.entries && channelDirectoryName(network->second, a.text) &&
                   std::ranges::find(*directory.entries, a.text, &ChannelDirectoryEntry::name) !=
                       directory.entries->end()) {
            if (const auto *joined = findBuffer(a.buffer + "/" + fold(a.buffer, a.text));
                joined && joined->joined)
                model.activeBuffer = joined->id;
            else
                command(source, "/join " + a.text);
            model.channelDirectory.open = false;
        }
        return;
    }
    if (a.type.starts_with("dcc-")) {
        dccAction(a);
        return;
    }
    if (a.type == "setup-connect" || a.type == "setup-offline") {
        setupConnection(a);
        return;
    }
    if (a.type == "trust-certificate") {
        const auto network = model.networks.find(a.buffer);
        const auto profile = std::ranges::find(model.servers, a.buffer, &ServerConfig::name);
        if (network == model.networks.end() || profile == model.servers.end())
            return;
        auto &n = network->second;
        const auto endpoint =
            profile->sojuParent.empty()
                ? profile
                : std::ranges::find(model.servers, profile->sojuParent, &ServerConfig::name);
        if (n.state != "Failed" || n.sessionGeneration != a.requestId || !n.certificateChallenge ||
            n.certificateChallenge->sha256 != a.text || endpoint == model.servers.end() ||
            (endpoint != profile && !endpoint->sojuAccount) || !endpoint->tls ||
            !n.certificateChallenge->matches(endpoint->host, endpoint->port)) {
            report("The connection changed. Retry before reviewing its certificate.", a.buffer);
            return;
        }
        if (!savingAllowed_) {
            n.error = "Configuration cannot be written. Certificate trust was not saved.";
            report(n.error, a.buffer);
            return;
        }
        auto previous = std::exchange(endpoint->trustedCertificate, n.certificateChallenge);
        try {
            storage_.saveProfiles(model);
        } catch (const std::exception &error) {
            endpoint->trustedCertificate = std::move(previous);
            n.error = error.what();
            report(n.error, a.buffer);
            return;
        }
        auto linked = pendingLinkChannels_.extract(endpoint->name);
        connect(endpoint->name);
        if (!linked.empty())
            pendingLinkChannels_.insert(std::move(linked));
        return;
    }
    if (a.type == "onboarding-join") {
        firstJoin(a);
        return;
    }
    if (a.type == "private-note") {
        savePrivateNote(a);
        return;
    }
    if (a.type == "global-search" || a.type == "bookmarks" || a.type == "activity-filter") {
        auto value = [&](const char *name) {
            const auto field = a.attributes.find(name);
            return field == a.attributes.end() ? string{} : field->second;
        };
        cancelSearchJump();
        if (a.type == "activity-filter") {
            activityFilter_ = {{}, value("server"), value("target"), value("sender")};
            activityKind_ = a.extra;
            model.activeBuffer = GlobalMentionsBufferId;
        } else {
            const bool search = a.type == "global-search";
            if (search)
                globalSearchFilter_ = {a.text, value("server"), value("target"), value("sender")};
            auto &feed = model.buffers[search ? GlobalSearchBufferId : BookmarksBufferId];
            feed.id = search ? GlobalSearchBufferId : BookmarksBufferId;
            feed.kind = "search";
            feed.title = feed.target = search ? "Global history search" : "Message bookmarks";
            model.activeBuffer = feed.id;
        }
        ++mentionsLiveRevision_;
        refreshMentions();
        return;
    }
    if (a.type == "bookmark" || a.type == "remove-bookmark") {
        const auto *origin = findBuffer(a.buffer);
        if (!savingAllowed_ || !origin)
            return;
        const auto row = std::find_if(origin->messages.begin(), origin->messages.end(),
                                      [&](const Message &m) { return m.id == a.text; });
        if (row == origin->messages.end() || row->deleted || row->presence || row->pending)
            return;
        const string &id = row->sourceBuffer.empty() ? a.buffer : row->sourceBuffer;
        const string &messageId = row->sourceBuffer.empty() ? row->id : row->sourceId;
        auto source = storage_.sourceBuffer(id);
        auto message = storage_.message(id, messageId);
        if (!source || !message || message->deleted || message->presence || message->pending ||
            (!row->sourceBuffer.empty() &&
             (source->server != row->sourceServer || source->target != row->sourceTarget)) ||
            !sourceBodyVisible(model, *source, message->nick, message->own) ||
            !collectionUnredacted(id, messageId))
            return;
        const auto saved = storage_.toggleBookmark(id, messageId, a.type == "remove-bookmark");
        activityStatusBuffer_.clear();
        model.status = saved ? "Message bookmarked" : "Bookmark removed";
        refreshMentions();
        return;
    }
    if (a.type == "close_buffer" &&
        (a.buffer == GlobalSearchBufferId || a.buffer == BookmarksBufferId ||
         a.buffer == ChatSummariesBufferId)) {
        model.buffers.erase(a.buffer);
        if (model.activeBuffer == a.buffer)
            model.activeBuffer = model.buffers.empty() ? "" : model.buffers.begin()->first;
        if (a.buffer != ChatSummariesBufferId)
            ++mentionsLiveRevision_;
        return;
    }
    if (a.type == "search-jump") {
        jumpSearch(a.buffer, a.text);
        return;
    }
    if (a.type == "source-jump" || a.type == "global-mentions")
        cancelSearchJump();
    if (a.type == "global-mentions") {
        model.activeBuffer = GlobalMentionsBufferId;
        refreshMentions();
        return;
    }
    if (a.type == "source-jump") {
        jumpSource(a.buffer, a.text);
        return;
    }
    if (a.type.starts_with("sidebar-")) {
        if (!savingAllowed_) {
            report("Configuration errors must be fixed before saving; original files are unchanged");
            return;
        }
        auto sidebar = model.settings.sidebar;
        const auto isChat = [&](const string &id) {
            const auto found = model.buffers.find(id);
            return found != model.buffers.end() &&
                   (found->second.kind == "channel" || found->second.kind == "query");
        };
        const auto profile = [&](const string &id) {
            return std::ranges::find(model.servers, id, &ServerConfig::name);
        };
        const auto isNetwork = [&](const string &id) {
            return profile(id) != model.servers.end() || model.networks.contains(id);
        };
        const auto appendNetworks = [&] {
            set<string> seen(sidebar.networks.begin(), sidebar.networks.end());
            for (const auto &config : model.servers)
                if (seen.insert(config.name).second)
                    sidebar.networks.push_back(config.name);
            for (const auto &[name, network] : model.networks)
                if (seen.insert(name).second)
                    sidebar.networks.push_back(name);
        };
        if (a.type == "sidebar-hide-muted" && isNetwork(a.buffer)) {
            if (a.text == "on")
                sidebar.hideMuted.insert(a.buffer);
            else
                sidebar.hideMuted.erase(a.buffer);
        } else if (a.type == "sidebar-manual-order") {
            sidebar.manualOrder = a.text == "on";
            if (sidebar.manualOrder) {
                appendNetworks();
                set<string> seen(sidebar.conversations.begin(), sidebar.conversations.end());
                for (const auto &pin : model.settings.pinnedBuffers)
                    if (seen.insert(pin).second)
                        sidebar.conversations.push_back(pin);
                vector<const Buffer *> chats;
                for (const auto &[id, buffer] : model.buffers)
                    if ((buffer.kind == "channel" || buffer.kind == "query") && !seen.contains(id))
                        chats.push_back(&buffer);
                std::sort(chats.begin(), chats.end(), [](const Buffer *left, const Buffer *right) {
                    return chatActivityBefore(*left, *right);
                });
                for (const auto *chat : chats)
                    sidebar.conversations.push_back(chat->id);
            }
        } else if (a.type == "sidebar-move-network" && sidebar.manualOrder &&
                   isNetwork(a.buffer) && isNetwork(a.text)) {
            const auto parent = [&](const string &id) -> std::string_view {
                const auto config = profile(id);
                if (config != model.servers.end() && !config->sojuAccount &&
                    !config->sojuParent.empty()) {
                    const auto group = profile(config->sojuParent);
                    if (group != model.servers.end() && group->sojuAccount)
                        return config->sojuParent;
                }
                return {};
            };
            if (parent(a.buffer) != parent(a.text))
                return;
            appendNetworks();
            if (!moveSidebarEntry(sidebar.networks, a.buffer, a.text, a.extra == "after",
                                  std::identity{}))
                return;
        } else if (a.type == "sidebar-move-chat" && sidebar.manualOrder &&
                   isChat(a.buffer) && isChat(a.text)) {
            set<string> seen(sidebar.conversations.begin(), sidebar.conversations.end());
            for (const auto &[id, buffer] : model.buffers)
                if ((buffer.kind == "channel" || buffer.kind == "query") && seen.insert(id).second)
                    sidebar.conversations.push_back(id);
            if (!moveSidebarEntry(sidebar.conversations, a.buffer, a.text, a.extra == "after",
                                  std::identity{}))
                return;
        } else if (a.type == "sidebar-category-select" && isChat(a.buffer)) {
            if (a.text.empty())
                sidebar.membership.erase(a.buffer);
            else if (sidebar.category(a.text) != sidebar.categories.end())
                sidebar.membership[a.buffer] = a.text;
        } else {
            const auto found = std::ranges::find(sidebar.categories, a.buffer, &SidebarCategory::id);
            if (a.type == "sidebar-category-create" || a.type == "sidebar-category-rename") {
                const auto first = a.text.find_first_not_of(" \t");
                if (first == string::npos || unsafeLine(a.text) || a.text.size() > 200) {
                    report("Use a nonempty category name up to 200 bytes.");
                    return;
                }
                const auto name = a.text.substr(first, a.text.find_last_not_of(" \t") - first + 1);
                const auto folded = irc::casefold(name, "ascii");
                const bool create = a.type == "sidebar-category-create";
                if (std::ranges::any_of(sidebar.categories, [&](const auto &category) {
                        return (create || category.id != a.buffer) &&
                               irc::casefold(category.name, "ascii") == folded;
                    })) {
                    report("A sidebar category already has that name.");
                    return;
                }
                if (create) {
                    auto id = localId();
                    if (isChat(a.buffer))
                        sidebar.membership[a.buffer] = id;
                    sidebar.categories.push_back({std::move(id), name});
                } else if (found != sidebar.categories.end()) {
                    found->name = name;
                }
            } else if (found == sidebar.categories.end()) {
                return;
            } else if (a.type == "sidebar-category-fold") {
                found->collapsed = !found->collapsed;
            } else if (a.type == "sidebar-category-delete") {
                sidebar.categories.erase(found);
                std::erase_if(sidebar.membership,
                              [&](const auto &entry) { return entry.second == a.buffer; });
            } else if (a.type == "sidebar-category-move") {
                moveSidebarEntry(sidebar.categories, a.buffer, a.text, a.extra == "after",
                                 &SidebarCategory::id);
            }
        }
        if (sidebar != model.settings.sidebar) {
            std::swap(sidebar, model.settings.sidebar);
            try {
                storage_.saveSettings(model.settings);
            } catch (const std::exception &error) {
                std::swap(sidebar, model.settings.sidebar);
                report(error.what());
            }
        }
        return;
    }
    Buffer *b = findBuffer(a.buffer);
    string server = b ? b->server : (model.servers.empty() ? string{} : model.servers.front().name);
    if (a.type == "pin_buffer") {
        const auto origin = model.buffers.find(a.buffer);
        if (origin == model.buffers.end() ||
            (origin->second.kind != "channel" && origin->second.kind != "query") ||
            (a.text != "on" && a.text != "off"))
            return;
        auto &pins = model.settings.pinnedBuffers;
        const bool pinned = std::find(pins.begin(), pins.end(), a.buffer) != pins.end();
        if (pinned == (a.text == "on"))
            return;
        if (!savingAllowed_) {
            report("Configuration errors must be fixed before saving; original files are unchanged",
                   origin->second.server);
            return;
        }
        auto previous = pins;
        if (a.text == "on")
            pins.insert(pins.begin(), a.buffer);
        else
            std::erase(pins, a.buffer);
        try {
            storage_.save(model);
        } catch (const std::exception &error) {
            pins = std::move(previous);
            report(error.what(), origin->second.server);
        }
        return;
    }
    if (a.type == "notification_network") {
        const auto level = notificationLevel(a.text);
        if (!level || std::none_of(model.servers.begin(), model.servers.end(),
                                   [&](const auto &profile) { return profile.name == a.buffer; }))
            return;
        if (!savingAllowed_) {
            report("Configuration errors must be fixed before saving; original files are unchanged",
                   a.buffer);
            return;
        }
        auto &levels = model.settings.notifications.networks;
        const auto found = levels.find(a.buffer);
        const auto previous = found == levels.end() ? std::nullopt : std::optional(found->second);
        if (*level == NotificationLevel::Direct)
            levels.erase(a.buffer);
        else
            levels.insert_or_assign(a.buffer, *level);
        try {
            storage_.saveSettings(model.settings);
        } catch (const std::exception &error) {
            if (previous)
                levels.insert_or_assign(a.buffer, *previous);
            else
                levels.erase(a.buffer);
            report(error.what(), a.buffer);
        }
        return;
    }
    if (a.type == "notification_buffer" || a.type == "mute_buffer" || a.type == "archive_buffer") {
        const auto origin = model.buffers.find(a.buffer);
        if (origin == model.buffers.end() ||
            (origin->second.kind != "channel" && origin->second.kind != "query"))
            return;
        const bool archive = a.type == "archive_buffer";
        auto level = notificationLevel(a.text).value_or(NotificationLevel::Inherit);
        if (a.type == "notification_buffer") {
            if (level == NotificationLevel::Inherit && a.text != notificationName(level))
                return;
        } else {
            if (a.text != "on" && a.text != "off")
                return;
            if (a.type == "mute_buffer")
                level = a.text == "on"
                            ? NotificationLevel::Muted
                            : networkNotificationLevel(model.settings, origin->second.server) ==
                                      NotificationLevel::Muted
                                  ? NotificationLevel::Direct
                                  : NotificationLevel::Inherit;
        }
        if (!savingAllowed_) {
            report("Configuration errors must be fixed before saving; original files are unchanged",
                   origin->second.server);
            return;
        }
        auto &chat = origin->second;
        const bool previousArchive = chat.archived;
        const auto previousLevel = chat.conversationNotificationLevel();
        const string previousActive = model.activeBuffer;
        if (archive)
            chat.archived = a.text == "on";
        else
            chat.setConversationNotificationLevel(level);
        if (archive && chat.archived && model.activeBuffer == chat.id)
            model.activeBuffer = buffer(chat.server, "*server*", "server").id;
        try {
            // This transaction includes the flags and selection, without unrelated
            // queued-send recovery or a second post-commit maintenance pass.
            storage_.save(model);
        } catch (const std::exception &error) {
            chat.archived = previousArchive;
            chat.setConversationNotificationLevel(previousLevel);
            model.activeBuffer = previousActive;
            report(error.what(), chat.server);
            return;
        }
        if (!archive && effectiveNotificationLevel(model.settings, chat) == NotificationLevel::Muted)
            clearActivityStatus(chat.id);
        return;
    }
    if (a.type == "soju-remove-account") {
        const string parent = a.buffer;
        if (std::none_of(model.servers.begin(), model.servers.end(),
                         [&](const auto &s) { return s.name == parent && s.sojuAccount; }))
            return;
        disconnect(parent);
        vector<string> retired;
        for (const auto &s : model.servers)
            if (s.sojuParent == parent || s.name == parent)
                retired.push_back(s.name);
        for (const auto &name : retired) {
            sojuRetired_.insert(name);
            model.networks.erase(name);
        }
        std::erase_if(model.servers,
                      [&](const auto &s) { return s.sojuParent == parent || s.name == parent; });
        save();
        return;
    }
    if (a.type == "open-server-log") {
        const string name = a.buffer.empty() ? a.text : a.buffer;
        if (std::none_of(model.servers.begin(), model.servers.end(),
                         [&](const auto &s) { return s.name == name; })) {
            report("Unknown server log");
            return;
        }
        model.activeBuffer = buffer(name, "*server*", "server").id;
        return;
    }
    if (a.type == "soju-set-enabled") {
        auto child = std::find_if(model.servers.begin(), model.servers.end(), [&](const auto &s) {
            return s.name == a.buffer && !s.sojuParent.empty();
        });
        if (child == model.servers.end())
            return;
        child->sojuEnabled = a.text == "1";
        const string name = child->name;
        if (child->sojuEnabled)
            connect(name);
        else
            disconnect(name);
        save();
        return;
    }
    if (a.type == "soju-associate-network") {
        auto profile = std::find_if(model.servers.begin(), model.servers.end(),
                                    [&](const auto &s) { return s.name == a.buffer; });
        auto parent = std::find_if(model.servers.begin(), model.servers.end(), [&](const auto &s) {
            return s.name == a.text && s.sojuAccount;
        });
        auto live = model.networks.find(a.text);
        if (profile == model.servers.end() || parent == model.servers.end() || profile == parent ||
            profile->sojuAccount || live == model.networks.end() ||
            !live->second.sojuNetworks.contains(a.extra)) {
            report("Choose an unassociated profile and an available discovered Soju network");
            return;
        }
        if (profile->sojuParent == a.text && profile->sojuNetworkId == a.extra)
            return;
        // Explicit association replaces only the binding, never merges histories.
        retireSoju(a.text, a.extra);
        profile = std::find_if(model.servers.begin(), model.servers.end(),
                               [&](const auto &s) { return s.name == a.buffer; });
        if (profile == model.servers.end())
            return;
        disconnect(profile->name);
        profile->sojuParent = a.text;
        profile->sojuNetworkId = a.extra;
        profile->bouncer = "soju:" + a.extra;
        profile->password.clear();
        profile->trustedCertificate.reset();
        profile->proxy.reset();
        const string name = profile->name;
        save();
        connect(name);
        return;
    }
    if (a.type == "soju-add-network" || a.type == "soju-change-network" ||
        a.type == "soju-delete-network") {
        const auto parent =
            std::find_if(model.servers.begin(), model.servers.end(),
                         [&](const auto &s) { return s.name == a.buffer && s.sojuAccount; });
        auto live = model.networks.find(a.buffer);
        if (parent == model.servers.end() || live == model.networks.end())
            return;
        auto &n = live->second;
        if (n.sojuMutationPending)
            return;
        n.sojuMutationError.clear();
        n.sojuMutationSucceeded = false;
        auto identity = std::find_if(model.identities.begin(), model.identities.end(),
                                     [&](const auto &i) { return i.name == parent->identity; });
        if (identity == model.identities.end() ||
            n.sojuSessionKey != sojuSessionKey(*parent, *identity)) {
            n.sojuMutationError = "Reconnect the Soju account after changing its configuration";
            return;
        }
        if (n.state != "Ready" || !n.caps.contains("soju.im/bouncer-networks") ||
            !client(a.buffer)) {
            n.sojuMutationError =
                "Connect an authenticated Soju account with network management support";
            return;
        }
        const string command = a.type == "soju-add-network"      ? "ADDNETWORK"
                               : a.type == "soju-change-network" ? "CHANGENETWORK"
                                                                 : "DELNETWORK";
        try {
            client(a.buffer)->sojuMutation(command, a.text, a.attributes);
            n.sojuMutationPending = true;
            n.sojuMutationCommand = command;
            n.sojuMutationId = a.text;
            sojuMutations_[a.buffer] = {command, a.text};
        } catch (const std::exception &) {
            n.sojuMutationError = "Invalid or unavailable Soju network operation";
        }
        return;
    }
    if (a.type == "save" || a.type == "save-connect") {
        const bool success = save();
        if (a.requestId && a.requestId == model.settingsSaveRequest) {
            const auto &previous = model.settingsSaveResult;
            if (success && previous.requestId && !previous.success && !previous.error.empty() &&
                model.status == previous.error)
                model.status.clear();
            model.settingsSaveResult = {a.requestId, success, success ? string{} : model.status};
        }
        if (success && a.type == "save-connect")
            connect(a.text.empty() ? server : a.text);
        return;
    }
    if (a.type == "quit") {
        invalidateDcc({});
        model.quit = true;
        save();
        return;
    }
    if (a.type == "connect" || a.type == "disconnect") {
        if (a.text.empty() && !b && !a.buffer.empty()) {
            // Network settings can target a utility buffer that has never been opened.
            constexpr std::string_view utilitySuffix = "/*server*";
            if (a.buffer.size() <= utilitySuffix.size() || !a.buffer.ends_with(utilitySuffix)) {
                model.status = "Action refers to a closed buffer";
                return;
            }
            server.assign(a.buffer, 0, a.buffer.size() - utilitySuffix.size());
        }
        const string &target = a.text.empty() ? server : a.text;
        if (target.empty()) {
            model.status = "Choose a network to connect or disconnect";
            return;
        }
        const auto profile = std::find_if(model.servers.begin(), model.servers.end(),
                                          [&](const auto &s) { return s.name == target; });
        if (profile != model.servers.end() && !profile->sojuParent.empty()) {
            action({"soju-set-enabled", target, a.type == "connect" ? "1" : "0", {}});
        } else if (a.type == "connect") {
            connect(target, b ? b->id : "");
        } else {
            disconnect(target);
        }
        return;
    }
    if (a.type == "clear_history") {
        clear(nullptr);
        return;
    }
    if (a.type == "read-all") {
        bool success = true;
        for (auto &[id, buffer] : model.buffers)
            if (inReadAllScope(buffer))
                success = markRead(buffer, true) && success;
        if (a.requestId)
            model.readAllResult = {a.requestId, success};
        if (success)
            model.status = "All buffers marked as read";
        return;
    }
    if (!b && !a.buffer.empty()) {
        model.status = "Action refers to a closed buffer";
        return;
    }
    if (!b && (a.type == "join" || a.type == "query" || a.type == "command"))
        b = &buffer(server, "*server*", "server");
    if (!b) {
        report("Action refers to a closed buffer: " + a.buffer, server);
        return;
    }
    // Aggregate rows have no network, composer or mutable source identity.
    if (b->kind == "mentions" || b->kind == "summary")
        return;
    auto c = client(b->server);
    if (a.type == "channel-tools-open") {
        const auto network = model.networks.find(b->server);
        if (b->kind != "channel" || !b->joined || !c || network == model.networks.end() ||
            network->second.state != "Ready") {
            report("Channel tools require a live joined channel", b->server, b->id);
            return;
        }
        auto &tools = model.channelTools;
        const auto revision = tools.revision + 1;
        if (tools.buffer == b->id && tools.server == b->server &&
            tools.sessionGeneration == network->second.sessionGeneration) {
            tools.open = true;
            if (tools.modesLoading) {
                const auto pending = commandOrigins_.find(tools.modesRequest);
                if (pending != commandOrigins_.end() && pending->second.server == b->server &&
                    pending->second.sessionGeneration == network->second.sessionGeneration &&
                    pending->second.channelQuery == "modes" &&
                    fold(b->server, pending->second.channelTarget) == fold(b->server, b->target) &&
                    model.now - pending->second.started < 120)
                    return;
                finishChannelQuery(tools.modesRequest, "Channel query is no longer pending");
            }
            tools.modesKnown = false;
            tools.modes.clear();
            tools.modesError.clear();
            for (auto &list : tools.lists)
                if (!list.loading)
                    list = {};
        } else {
            tools = {};
            tools.buffer = b->id;
            tools.server = b->server;
            tools.sessionGeneration = network->second.sessionGeneration;
        }
        tools.revision = revision;
        tools.open = true;
        enqueueCommand(*b, "MODE " + b->target, "modes", b->target);
        return;
    }
    if (a.type == "channel-list-refresh" || a.type == "channel-list-add" ||
        a.type == "channel-list-remove") {
        auto &tools = model.channelTools;
        const auto network = model.networks.find(b->server);
        if (!tools.open || tools.buffer != b->id || !b->joined || !c ||
            network == model.networks.end() || network->second.state != "Ready" ||
            tools.sessionGeneration != network->second.sessionGeneration ||
            tools.sessionGeneration != a.requestId || a.extra.size() != 2)
            return;
        const auto index = channelListIndex(a.extra.front());
        if (index == channelListKinds.size())
            return;
        const char mode = channelListMode(network->second, a.extra.front());
        auto &list = tools.lists[index];
        if (!mode || mode != a.extra[1] || list.loading)
            return;
        if (a.type == "channel-list-refresh") {
            enqueueCommand(*b, "MODE " + b->target + " +" + mode, a.extra.substr(0, 1),
                           b->target, mode);
            return;
        }
        const auto self = std::ranges::find_if(b->nicks, [&](const Nick &nick) {
            return fold(b->server, nick.name) == fold(b->server, network->second.nick);
        });
        const bool remove = a.type == "channel-list-remove";
        if (!channelMaskToken(a.text) || self == b->nicks.end() ||
            !channelHasPrivilege(network->second, *self, 'o') ||
            (remove && (!list.known || !list.error.empty() ||
                        std::ranges::find(list.entries, a.text, &ChannelMask::mask) ==
                            list.entries.end()))) {
            report("The list, exact mask, or channel privileges are no longer current", b->server,
                   b->id);
            return;
        }
        enqueueCommand(*b, "MODE " + b->target + (remove ? " -" : " +") + mode + " " + a.text);
        return;
    }
    if (a.type == "command") {
        const auto submission = a.attributes.find("local-submission");
        command(*b, a.text, a.handoff,
                submission == a.attributes.end() ? string{} : submission->second);
        return;
    }
    if (a.type == "read") {
        markRead(*b, false, a.text);
        return;
    }
    if (a.type == "send") {
        const auto fallback = a.attributes.find("reply-nick");
        const auto submission = a.attributes.find("local-submission");
        send(*b, a.text, a.extra, false, "",
             fallback == a.attributes.end() ? string{} : fallback->second, {}, {}, a.handoff,
             submission == a.attributes.end() ? string{} : submission->second);
        return;
    }
    if (a.type == "retry-send" || a.type == "delete-send") {
        waitingSendAction(*b, a);
        return;
    }
    if (a.type == "typing") {
        if (c && model.settings.typingSend)
            c->typing(b->target, a.text);
        return;
    }
    if (a.type == "join") {
        command(*b, "/join " + a.text);
        return;
    }
    if (a.type == "query") {
        if (a.text.empty() || unsafeLine(a.text) || a.text.find_first_of(" \t,") != string::npos) {
            report("Invalid nickname", b->server);
            return;
        }
        auto &query = buffer(b->server, a.text, "query");
        model.activeBuffer = query.id;
        requestHistory(query, "", true);
        return;
    }
    if (a.type == "whois") {
        if (b->server.empty())
            return;
        if (!c || model.networks[b->server].state != "Ready") {
            if (!a.text.empty() && !unsafeLine(a.text) && a.text.find(' ') == string::npos)
                openWhoisProfile(*b, a.text, "local-whois-" + localId(), false);
        } else {
            command(*b, "/whois " + a.text);
        }
        return;
    }
    if (a.type == "react" || a.type == "redact") {
        if (b->kind == "search" || !c || a.extra.empty())
            return;
        if (a.extra.starts_with("local:")) {
            report("This message has no server ID for remote interaction", b->server);
            return;
        }
        if (a.type == "react") {
            const auto network = model.networks.find(b->server);
            const auto message = std::find_if(b->messages.begin(), b->messages.end(),
                                              [&](const auto &m) { return m.id == a.extra; });
            if (network == model.networks.end() || message == b->messages.end() ||
                message->deleted || message->presence || message->pending || unsafeLine(a.extra) ||
                effectiveFoolDisplay(model, *b, message->nick, message->own) ==
                    FoolDisplay::Hidden ||
                a.extra.find_first_of(" \t") != string::npos)
                return;
            const auto &net = network->second;
            const bool tags = std::any_of(net.caps.begin(), net.caps.end(), [](const auto &cap) {
                return cap == "message-tags" || cap.starts_with("message-tags=");
            });
            bool removing = false;
            if (auto reaction = message->reactions.find(a.text);
                reaction != message->reactions.end())
                removing = std::any_of(
                    reaction->second.begin(), reaction->second.end(), [&](const auto &nick) {
                        return fold(b->server, nick) == fold(b->server, net.nick);
                    });
            if (net.state != "Ready" || !tags ||
                !irc::clientTagAllowed(net.clientTagDeny, "+reply") ||
                !irc::clientTagAllowed(net.clientTagDeny,
                                       removing ? "+draft/unreact" : "+draft/react"))
                return;
            c->react(b->target, a.extra, a.text, removing);
        } else
            c->redact(b->target, a.extra);
        return;
    }
    if (a.type == "history-gap") {
        if (b->loading)
            return;
        int64_t id = 0;
        const auto parsed = std::from_chars(a.text.data(), a.text.data() + a.text.size(), id);
        if (parsed.ec != std::errc{} || parsed.ptr != a.text.data() + a.text.size() || id <= 0)
            return;
        const auto gap = std::find_if(b->historyState.gaps.begin(), b->historyState.gaps.end(),
                                      [&](const auto &value) { return value.id == id; });
        if (gap == b->historyState.gaps.end() || gap->unavailable)
            return;
        HistoryRequest request;
        request.target = b->target;
        request.direction = HistoryDirection::Before;
        request.first = gap->newer;
        enqueueHistory(*b, std::move(request), id);
        return;
    }
    if (a.type == "history") {
        if (b->loading)
            return;
        const auto *oldestLoaded = oldestHistoryMessage(*b);
        string before = a.extra.empty() ? (oldestLoaded ? oldestLoaded->id : string{}) : a.extra;
        if ((b->kind == "channel" || b->kind == "query") && !a.extra.empty())
            for (const auto &row : b->messages)
                if (row.id == a.extra && !isHistoryWindowMessage(row)) {
                    before = oldestLoaded ? oldestLoaded->id : string{};
                    break;
                }
        if (loadLocalHistory(*b, 200, before))
            return;
        if (b->historyState.beginning)
            return;
        string remote = before;
        // Locally assigned ids are not valid CHATHISTORY selectors.
        if (remote.starts_with("local:") || remote.starts_with("local-")) {
            const auto row = std::find_if(b->messages.begin(), b->messages.end(),
                                          [&](const auto &value) { return value.id == remote; });
            remote = row != b->messages.end() && !row->time.empty() ? "timestamp=" + row->time
                                                                    : string{};
        }
        requestHistory(*b, remote, false);
        return;
    }
    if (a.type == "search") {
        if (b->kind == "search") {
            auto *source = b->searchSource.empty() ? nullptr : findBuffer(b->searchSource);
            if (!source || source->kind == "search" || source->server != b->server) {
                report("Choose a conversation to search", b->server);
                return;
            }
            b = source;
        }
        const string query = lower(a.text), source = b->id, name = b->server;
        cancelSearchJump();
        if (const auto previous = searchRequests_.find(name); previous != searchRequests_.end())
            activeHistory_.erase(previous->second.label);
        searchRequests_.erase(name);
        auto &results = buffer(name, "*search*", "search");
        results.loading =
            std::any_of(activeHistory_.begin(), activeHistory_.end(), [&](const auto &v) {
                return v.second == results.id && !initialHistory_.contains(v.first);
            });
        results.searchSource = source;
        reviseMessages(results);
        results.messages.clear();
        results.title = "Search: " + a.text;
        if (!query.empty()) {
            vector<Message> messages;
            try {
                messages =
                    storage_.history(source, std::clamp(model.settings.maxMessages, 1, 100000));
            } catch (const std::exception &e) {
                report(e.what(), name);
            }
            std::set<std::string_view> seen;
            for (const auto &m : b->messages)
                if (m.deleted)
                    seen.insert(m.id);
            const auto limit = static_cast<size_t>(std::clamp(model.settings.maxMessages, 1, 2000));
            // ponytail: a 2k search view; page results if larger searches need navigation.
            auto match = [&](const Message &m) {
                if (m.deleted || m.presence || m.pending || results.messages.size() >= limit ||
                    !sourceBodyVisible(model, *b, m.nick, m.own) || !seen.insert(m.id).second ||
                    lower(m.text).find(query) == string::npos)
                    return;
                Message row = m;
                row.id = "search:" + fold(name, b->target) + ":" + m.id;
                row.sourceBuffer = source;
                row.sourceId = m.id;
                row.sourceServer = name;
                row.sourceTarget = b->target;
                row.sendStatus = SendStatus::None;
                row.activity = ActivityKind::None;
                row.history = true;
                results.messages.push_back(std::move(row));
            };
            for (const auto &m : messages)
                match(m);
            for (const auto &m : b->messages)
                match(m);
            const auto &caps = model.networks[name].caps;
            if (c && caps.contains("soju.im/search") && !unsafeLine(a.text)) {
                const auto label = localId();
                searchRequests_[name] = {label, source, name, b->target,
                                         model.networks[name].sessionGeneration};
                try {
                    c->search(b->target, a.text, label);
                } catch (const std::exception &error) {
                    searchRequests_.erase(name);
                    report("Search: " + string(error.what()), name);
                }
            }
        }
        model.activeBuffer = results.id;
        return;
    }
    if (a.type == "close_buffer") {
        const string id = b->id;
        if (b->kind == "server") {
            report("Disconnect the server instead of closing its utility buffer", b->server);
            return;
        }
        vector<string> submissions;
        for (const auto &send : waitingSends_)
            if (send.buffer == id)
                submissions.push_back(send.label);
        for (const auto &[label, queued] : queuedSends_)
            if (queued.buffer == id)
                submissions.emplace_back(label);
        for (const auto &[key, pending] : pending_)
            if (pending.buffer == id && !pending.label.empty())
                submissions.emplace_back(submissionRoot(pending.label));
        for (const auto &message : b->messages)
            if (message.own && message.pending && !message.label.empty())
                submissions.emplace_back(submissionRoot(message.label));
        std::sort(submissions.begin(), submissions.end());
        submissions.erase(std::unique(submissions.begin(), submissions.end()), submissions.end());
        if (savingAllowed_)
            storage_.closeBuffer(*b, submissions);
        if (std::erase(model.settings.pinnedBuffers, id) && savingAllowed_)
            storage_.saveSettings(model.settings);
        for (const auto &label : submissions)
            failedSubmissions_[label] = model.now;
        std::erase_if(waitingSends_, [&](const auto &send) { return send.buffer == id; });
        for (auto queued = queuedSends_.begin(); queued != queuedSends_.end();) {
            if (queued->second.buffer != id) {
                ++queued;
                continue;
            }
            queued = queuedSends_.erase(queued);
        }
        if (b->kind == "channel")
            for (auto &s : model.servers)
                if (s.name == b->server)
                    std::erase_if(s.channels, [&](const auto &target) {
                        return fold(b->server, target) == fold(b->server, b->target);
                    });
        if (b->kind == "channel" && b->joined)
            try {
                command(*b, "/part " + b->target);
            } catch (const std::exception &error) {
                report(error.what(), b->server);
            }
        for (auto group = presenceGroups_.begin(); group != presenceGroups_.end();) {
            std::erase_if(group->second.events, [&](const auto &e) {
                return e.server == b->server &&
                       fold(b->server, e.target) == fold(b->server, b->target);
            });
            if (group->second.events.empty())
                group = presenceGroups_.erase(group);
            else
                ++group;
        }
        if (searchJump_ && (searchJump_->sourceBuffer == id || searchJump_->searchBuffer == id))
            cancelSearchJump();
        std::erase_if(searchRequests_, [&](const auto &entry) {
            if (entry.second.source != id && !(b->kind == "search" && entry.first == b->server))
                return false;
            activeHistory_.erase(entry.second.label);
            for (auto &[bufferId, results] : model.buffers)
                if (results.kind == "search" && results.server == entry.first)
                    results.loading = std::any_of(
                        activeHistory_.begin(), activeHistory_.end(), [&](const auto &v) {
                            return v.second == bufferId && !initialHistory_.contains(v.first);
                        });
            return true;
        });
        cancelHistory(*b);
        namesCache_.erase(id);
        namesInProgress_.erase(id);
        std::erase_if(activeHistory_, [&](const auto &item) { return item.second == id; });
        if (const auto request = commandOrigins_.find(model.whoisProfile.requestId);
            request != commandOrigins_.end() && request->second.buffer == id) {
            model.whoisProfile.open = model.whoisProfile.loading = false;
            ++model.whoisProfile.revision;
        }
        if (model.channelTools.buffer == id) {
            invalidateChannelTools("Channel buffer closed");
            model.channelTools.open = false;
        }
        std::erase_if(commandOrigins_, [&](const auto &item) { return item.second.buffer == id; });
        if (b->kind != "search")
            messageCount_ -= b->messages.size();
        clearAvatar(*b);
        model.buffers.erase(id);
        peersDirty_ = true;
        ++mentionsLiveRevision_;
        if (model.pendingSourceJump.buffer == id) {
            model.pendingSourceJump.buffer.clear();
            model.pendingSourceJump.message.clear();
            ++model.pendingSourceJump.revision;
        }
        requestedHistory_.erase(id);
        std::erase_if(pending_, [&](const auto &entry) { return entry.second.buffer == id; });
        std::erase_if(activity_,
                      [&](const auto &entry) { return entry.first.starts_with(id + "\n"); });
        for (auto &[key, value] : model.settings.workspace)
            if (value == id &&
                (key == "visible_buffers" || key.starts_with("last_buffer:") ||
                 (!key.empty() && std::all_of(key.begin(), key.end(), [](unsigned char c) {
                     return c >= '0' && c <= '9';
                 }))))
                value.clear();
        if (model.activeBuffer == id)
            model.activeBuffer = buffer(server, "*server*", "server").id;
        return;
    }
    report("Unknown UI action: " + a.type, server);
}
void Application::openWhoisProfile(const Buffer &source, const string &nick, const string &request,
                                   bool loading) {
    clearWhoisMetadata();
    peersDirty_ = true;
    const auto revision = model.whoisProfile.revision + 1;
    auto &profile = model.whoisProfile;
    profile = {};
    profile.requestId = request;
    profile.server = source.server;
    profile.target = nick;
    if (const auto network = model.networks.find(source.server); network != model.networks.end())
        profile.sessionGeneration = network->second.sessionGeneration;
    profile.revision = revision;
    profile.open = true;
    profile.loading = loading;
    if (!loading)
        profile.error = "WHOIS is unavailable while disconnected.";
    if (savingAllowed_ && !profile.server.empty())
        try {
            profile.privateNote = storage_.nickNote(profile.server, fold(profile.server, nick));
            profile.privateNoteAvailable = true;
        } catch (const std::exception &error) {
            profile.privateNoteError = error.what();
        }
}

void Application::savePrivateNote(const Action &a) {
    auto &profile = model.whoisProfile;
    if (profile.requestId != a.extra || !profile.privateNoteAvailable ||
        !savingAllowed_)
        return;
    profile.privateNoteError.clear();
    try {
        if (a.text.size() > 16384)
            throw std::invalid_argument("Private notes are limited to 16 KiB.");
        storage_.saveNickNote(profile.server, fold(profile.server, profile.target), a.text);
        profile.privateNote = a.text;
    } catch (const std::exception &error) {
        profile.privateNoteError = error.what();
    }
    ++profile.revision;
}

bool Application::collectionUnredacted(const string &id, std::string_view messageId) const {
    const auto source = unsavedSources_.find(id);
    return source == unsavedSources_.end() ||
           std::none_of(source->second.messages.begin(), source->second.messages.end(),
                        [&](const Message &m) { return m.id == messageId && m.deleted; });
}

void Application::refreshCollection(Buffer &feed, Collection kind, const CollectionFilter &filter) {
    vector<Message> rows;
    try {
        if (savingAllowed_)
            rows = storage_.collection(model, kind, filter,
                                       [&](const string &id, std::string_view messageId) {
                                           return collectionUnredacted(id, messageId);
                                       });
    } catch (const std::exception &error) {
        report(error.what());
    }
    if (!std::ranges::equal(feed.messages, rows)) {
        feed.messages.assign(std::make_move_iterator(rows.begin()), std::make_move_iterator(rows.end()));
        reviseMessages(feed);
    }
}

void Application::refreshMentions() {
    if (model.buffers.empty() && model.activeBuffer != GlobalMentionsBufferId)
        return;
    string networkKey;
    for (const auto &[name, network] : model.networks)
        networkKey += std::to_string(name.size()) + ":" + name +
                      std::to_string(network.nick.size()) + ":" + network.nick +
                      network.caseMapping;
    networkKey += ":" + std::to_string(int(model.settings.foolDisplay)) + ":" +
                  std::to_string(model.settings.retentionDays);
    for (const auto &rule : model.settings.foolRules)
        networkKey += "|" + std::to_string(rule.nick.size()) + ":" + rule.nick +
                      std::to_string(rule.server.size()) + ":" + rule.server +
                      char('0' + (rule.display ? 1 + int(*rule.display) : 0));
    for (const auto &[id, shown] : model.settings.bufferFools)
        networkKey += "|" + std::to_string(id.size()) + ":" + id + (shown ? "+" : "-");
    if (mentionsStorageRevision_ == storage_.revision() &&
        mentionsBuiltRevision_ == mentionsLiveRevision_ && networkKey == mentionsNetworkKey_)
        return;
    map<string, Buffer> sources;
    try {
        if (savingAllowed_)
            sources = storage_.mentionSources(model.networks);
    } catch (const std::exception &error) {
        model.mentionSources.clear();
        model.mentionSourcesRevision = ++messageRevision_;
        for (const auto id : {GlobalMentionsBufferId, GlobalSearchBufferId, BookmarksBufferId})
            if (auto *feed = findBuffer(id)) {
                feed->messages.clear();
                reviseMessages(*feed);
            }
        report(error.what());
        return;
    }
    if (auto *search = findBuffer(GlobalSearchBufferId))
        refreshCollection(*search, Collection::Search, globalSearchFilter_);
    if (auto *bookmarks = findBuffer(BookmarksBufferId))
        refreshCollection(*bookmarks, Collection::Bookmarks, {});
    Buffer reactions;
    reactions.kind = "mentions";
    if (activityKind_ != "Mentions")
        refreshCollection(reactions, Collection::Reactions, activityFilter_);
    set<std::pair<string, string>> tombstones;
    for (const auto &[id, source] : unsavedSources_)
        for (const auto &row : source.messages)
            if (row.deleted)
                tombstones.emplace(id, row.id);
    auto merge = [&](const Buffer &live) {
        if ((live.kind != "channel" && live.kind != "query") || live.server.empty() ||
            live.target.empty())
            return;
        auto &source = sources[live.id];
        source.id = live.id;
        source.server = live.server;
        source.target = live.target;
        source.title = live.title;
        source.kind = live.kind;
        map<string, Message> rows;
        for (auto &message : source.messages)
            rows.emplace(message.id, std::move(message));
        source.messages.clear();
        for (const auto &row : live.messages) {
            auto old = rows.find(row.id);
            Message message = row;
            message.deleted |= tombstones.contains({live.id, message.id});
            if (old != rows.end()) {
                message.mention |= old->second.mention;
                if (message.mentionNick.empty())
                    message.mentionNick = old->second.mentionNick;
                message.storageSequence = old->second.storageSequence;
                message.orderingTimestamp = old->second.orderingTimestamp;
                message.historyOrder = old->second.historyOrder;
                rows.erase(old);
            }
            const auto network = model.networks.find(live.server);
            if ((!message.mention || message.mentionNick.empty()) && !message.own &&
                !message.presence && !message.deleted && network != model.networks.end() &&
                actualNickMention(message.text, network->second.nick,
                                  network->second.caseMapping)) {
                message.mention = true;
                message.mentionNick = network->second.nick;
            }
            if (!message.id.empty() && message.mention && !message.own && !message.presence &&
                !message.deleted)
                rows.emplace(message.id, std::move(message));
        }
        for (auto &[key, message] : rows)
            source.messages.push_back(std::move(message));
    };
    for (const auto &[id, source] : unsavedSources_)
        merge(source);
    for (const auto &[id, live] : model.buffers)
        merge(live);
    auto retainContext = [&](const Message &row) {
        if (row.sourceBuffer.empty() || sources.contains(row.sourceBuffer))
            return;
        try {
            auto source = storage_.sourceBuffer(row.sourceBuffer);
            if (source && source->server == row.sourceServer && source->target == row.sourceTarget)
                sources.emplace(row.sourceBuffer, std::move(*source));
        } catch (const std::exception &error) {
            report(error.what(), row.sourceServer);
        }
    };
    for (auto &[id, results] : model.buffers) {
        if (results.kind != "search" || results.server.empty())
            continue;
        if (std::erase_if(results.messages, [&](const Message &row) {
                if (savingAllowed_)
                    retainContext(row);
                const auto source = sources.find(row.sourceBuffer);
                return source == sources.end() ||
                       !sourceBodyVisible(model, source->second, row.nick, row.own);
            }))
            reviseMessages(results);
    }
    if (savingAllowed_)
        for (const auto &row : reactions.messages)
            retainContext(row);
    const auto cutoff = epoch() - int64_t(std::max(0, model.settings.retentionDays)) * 86400;
    auto older = [](const Message &a, const Message &b) {
        const auto at = a.orderingTimestamp > 0 ? a.orderingTimestamp : a.timestamp;
        const auto bt = b.orderingTimestamp > 0 ? b.orderingTimestamp : b.timestamp;
        if (at != bt)
            return at < bt;
        if (markerFraction(a.time) != markerFraction(b.time))
            return markerFraction(a.time) < markerFraction(b.time);
        if (historyRank(a) != historyRank(b))
            return historyRank(a) < historyRank(b);
        if (a.storageSequence != b.storageSequence)
            return a.storageSequence < b.storageSequence;
        if (a.arrival != b.arrival)
            return a.arrival < b.arrival;
        return a.id < b.id;
    };
    for (auto &[id, source] : sources) {
        if (model.settings.retentionDays > 0)
            std::erase_if(source.messages, [&](const auto &message) {
                const auto at =
                    message.orderingTimestamp > 0 ? message.orderingTimestamp : message.timestamp;
                return at > 0 && at < cutoff;
            });
        std::stable_sort(source.messages.begin(), source.messages.end(), older);
        source.sourceMessageIndex.clear();
        for (size_t i = 0; i < source.messages.size(); ++i)
            source.sourceMessageIndex.emplace(source.messages[i].id, i);
        const auto old = model.mentionSources.find(id);
        source.messagesRevision =
            old != model.mentionSources.end() && old->second.messages == source.messages
                ? old->second.messagesRevision
                : ++messageRevision_;
    }
    model.mentionSources = std::move(sources);
    model.mentionSourcesRevision = ++messageRevision_;
    // Backfilled positives are recorded facts even before a failed live write is retried.
    auto preserveClassified = [&](Buffer &source) {
        const auto retained = model.mentionSources.find(source.id);
        if (retained == model.mentionSources.end())
            return;
        for (auto &row : source.messages) {
            const auto found = retained->second.sourceMessageIndex.find(row.id);
            if (found != retained->second.sourceMessageIndex.end()) {
                if (!row.mention || (row.mentionNick.empty() &&
                                     !retained->second.messages[found->second].mentionNick.empty()))
                    ++source.messagesContentRevision;
                row.mention = true;
                if (row.mentionNick.empty())
                    row.mentionNick = retained->second.messages[found->second].mentionNick;
            }
        }
    };
    for (auto &[id, source] : unsavedSources_)
        preserveClassified(source);
    for (auto &[id, live] : model.buffers) {
        if (live.kind == "mentions")
            continue;
        live.sourceMessageIndex.clear();
        preserveClassified(live);
        for (size_t i = 0; i < live.messages.size(); ++i)
            live.sourceMessageIndex.emplace(live.messages[i].id, i);
    }
    auto &feed = model.buffers[GlobalMentionsBufferId];
    feed.id = GlobalMentionsBufferId;
    feed.kind = "mentions";
    feed.title = feed.target = "Mentions";
    feed.server.clear();
    feed.messages = std::move(reactions.messages);
    if (activityKind_ != "Reactions")
        for (const auto &[id, source] : model.mentionSources)
            for (const auto &message : source.messages) {
                if (isFool(model, source.server, message.nick) ||
                    !collectionMatches(model, activityFilter_, source, message.nick))
                    continue;
                auto row = message;
                row.sourceBuffer = id;
                row.sourceId = message.id;
                row.sourceServer = source.server;
                row.sourceTarget = source.target;
                row.id = std::to_string(id.size()) + ":" + id + message.id;
                row.history = true;
                feed.messages.push_back(std::move(row));
            }
    std::stable_sort(feed.messages.begin(), feed.messages.end(),
                     [&](const auto &a, const auto &b) { return older(b, a); });
    reviseMessages(feed);
    if (!model.pendingSourceJump.buffer.empty()) {
        const auto &request = model.pendingSourceJump;
        const auto *live = findBuffer(request.buffer);
        const auto *row = sourceMessage(model, request.buffer, request.message);
        const auto retained = model.mentionSources.find(request.buffer);
        const auto *source = live                                     ? live
                             : retained == model.mentionSources.end() ? nullptr
                                                                      : &retained->second;
        bool valid = source && row && sourceBodyVisible(model, *source, row->nick, row->own);
        try {
            if (!row && savingAllowed_) {
                const auto message = storage_.message(request.buffer, request.message);
                const auto context = source ? std::nullopt : storage_.sourceBuffer(request.buffer);
                if (!source && context)
                    source = &*context;
                valid = message && !message->deleted && source &&
                        sourceBodyVisible(model, *source, message->nick, message->own);
            }
        } catch (...) {
            valid = false;
        }
        if (!valid) {
            model.pendingSourceJump.buffer.clear();
            model.pendingSourceJump.message.clear();
            ++model.pendingSourceJump.revision;
        }
    }
    mentionsStorageRevision_ = storage_.revision();
    mentionsBuiltRevision_ = mentionsLiveRevision_;
    mentionsNetworkKey_ = std::move(networkKey);
}

void Application::cancelSearchJump() {
    if (!searchJump_)
        return;
    const auto label = searchJump_->label;
    const auto source = searchJump_->sourceBuffer;
    retiredSearchHistory_.insert(label);
    searchJump_.reset();
    activeHistory_.erase(label);
    if (auto *b = findBuffer(source))
        b->loading = std::any_of(activeHistory_.begin(), activeHistory_.end(), [&](const auto &v) {
            return v.second == source && !initialHistory_.contains(v.first);
        });
}

void Application::jumpSearch(const string &searchId, const string &rowId) {
    cancelSearchJump();
    if (searchId == GlobalSearchBufferId || searchId == BookmarksBufferId ||
        searchId == GlobalMentionsBufferId)
        refreshMentions();
    const auto *search = findBuffer(searchId);
    if (!search || (search->kind != "search" && search->kind != "mentions"))
        return;
    const auto rowIt = std::find_if(search->messages.begin(), search->messages.end(),
                                    [&](const Message &row) { return row.id == rowId; });
    if (rowIt == search->messages.end())
        return;
    const Message row = *rowIt;
    if (searchId == GlobalSearchBufferId || searchId == BookmarksBufferId ||
        (searchId == GlobalMentionsBufferId && !row.reactionActor.empty())) {
        const auto source = savingAllowed_ ? storage_.sourceBuffer(row.sourceBuffer) : std::nullopt;
        if (source && source->server == row.sourceServer && source->target == row.sourceTarget &&
            sourceBodyVisible(model, *source, row.nick, row.own) &&
            (row.reactionActor.empty() || sourceBodyVisible(model, *source, row.reactionActor)))
            jumpSource(row.sourceBuffer, row.sourceId);
        return;
    }
    auto *liveSource = findBuffer(row.sourceBuffer);
    std::optional<Buffer> durableSource;
    if (!liveSource && savingAllowed_)
        durableSource = storage_.sourceBuffer(row.sourceBuffer);
    const Buffer *source = liveSource ? liveSource : durableSource ? &*durableSource : nullptr;
    if (!source) {
        const auto unsaved = unsavedSources_.find(row.sourceBuffer);
        if (unsaved != unsavedSources_.end())
            source = &unsaved->second;
    }
    if (!source) {
        const auto retained = model.mentionSources.find(row.sourceBuffer);
        if (retained != model.mentionSources.end())
            source = &retained->second;
    }
    if (!source || source->server != search->server || source->server != row.sourceServer ||
        source->target != row.sourceTarget ||
        (source->kind != "channel" && source->kind != "query") || row.deleted || row.presence ||
        row.pending || row.nick.empty())
        return;
    if (!sourceBodyVisible(model, *source, row.nick, row.own))
        return;
    if (model.settings.retentionDays > 0 && row.timestamp > 0 &&
        row.timestamp < epoch() - int64_t(model.settings.retentionDays) * 86400)
        return;
    if (!row.sourceId.empty() &&
        std::any_of(source->messages.begin(), source->messages.end(), [&](const Message &message) {
            return message.id == row.sourceId && message.deleted;
        }))
        return;
    std::optional<Message> stored;
    const Message *original =
        row.sourceId.empty() ? nullptr : sourceMessage(model, source->id, row.sourceId);
    if (const auto unsaved = unsavedSources_.find(source->id); unsaved != unsavedSources_.end())
        for (const auto &message : unsaved->second.messages)
            if (message.id == row.sourceId) {
                if (message.deleted)
                    return;
                if (!original)
                    original = &message;
                break;
            }
    if (!original && savingAllowed_ && !row.sourceId.empty()) {
        stored = storage_.message(source->id, row.sourceId);
        if (stored)
            original = &*stored;
    }
    if (original) {
        if (!original->deleted && !original->presence && !original->pending &&
            original->nick == row.nick && original->text == row.text &&
            original->reply == row.reply && original->action == row.action)
            jumpSource(source->id, row.sourceId);
        else
            report("Original message no longer matches search result", source->server);
        return;
    }
    if (!liveSource) {
        report("Original message history is unavailable", source->server);
        return;
    }
    auto *c = client(source->server);
    const auto &network = model.networks[source->server];
    if (!c || network.state != "Ready" ||
        (!network.caps.contains("chathistory") && !network.caps.contains("draft/chathistory")) ||
        (source->kind == "channel" && !source->joined)) {
        report("Original message history is unavailable", source->server);
        return;
    }
    const auto label = localId();
    searchJump_ = SearchJump{label,          searchId, source->id, source->server,
                             source->target, {},       row,        network.sessionGeneration,
                             model.now,      0};
    activeHistory_[label] = source->id;
    liveSource->loading = true;
    try {
        const string id = row.sourceId.starts_with("local:") || row.sourceId.starts_with("local-")
                              ? string{}
                              : row.sourceId;
        HistoryRequest request;
        request.target = source->target;
        request.direction = HistoryDirection::Around;
        request.first = {id, row.time};
        request.requestId = label;
        enqueueHistory(*liveSource, std::move(request));
    } catch (const std::exception &error) {
        const string server = source->server;
        cancelSearchJump();
        report("History: " + string(error.what()), server);
    }
}

void Application::jumpSource(const string &id, const string &messageId) {
    if (id.empty() || messageId.empty() || id == GlobalMentionsBufferId)
        return;
    refreshMentions();
    auto live = model.buffers.find(id);
    std::optional<Buffer> durableBuffer;
    std::optional<Message> durableMessage;
    const Message *message = nullptr;
    if (live != model.buffers.end())
        for (const auto &row : live->second.messages)
            if (row.id == messageId) {
                if (row.deleted)
                    return;
                message = &row;
                break;
            }
    const bool loaded = message != nullptr;
    try {
        if (const auto unsaved = unsavedSources_.find(id); unsaved != unsavedSources_.end())
            for (const auto &row : unsaved->second.messages)
                if (row.id == messageId) {
                    if (row.deleted)
                        return;
                    if (!message)
                        message = &row;
                    break;
                }
        if (savingAllowed_) {
            durableBuffer = storage_.sourceBuffer(id);
            if (!message) {
                durableMessage = storage_.message(id, messageId);
                if (durableMessage)
                    message = &*durableMessage;
            }
        }
        if (!message)
            message = sourceMessage(model, id, messageId);
        const Buffer *context = live != model.buffers.end() ? &live->second
                                : durableBuffer             ? &*durableBuffer
                                                            : nullptr;
        if (!context) {
            auto source = model.mentionSources.find(id);
            if (source != model.mentionSources.end())
                context = &source->second;
        }
        if (!context || !message || message->deleted || message->presence || message->pending ||
            !sourceBodyVisible(model, *context, message->nick, message->own))
            return;
        const auto orderedAt =
            message->orderingTimestamp > 0 ? message->orderingTimestamp : message->timestamp;
        if (model.settings.retentionDays > 0 && orderedAt > 0 &&
            orderedAt < epoch() - int64_t(model.settings.retentionDays) * 86400)
            return;
        const auto activate = [&] {
            model.activeBuffer = id;
            model.pendingSourceJump.buffer = id;
            model.pendingSourceJump.message = messageId;
            sourceJumpProtectedUntil_ = model.now;
            ++model.pendingSourceJump.revision;
        };
        if (loaded) {
            activate();
            return;
        }
        const Message selected = *message;
        auto history = savingAllowed_ && (durableMessage || live == model.buffers.end())
                           ? storage_.historyAround(id, selected)
                           : vector<Message>{};
        if (live == model.buffers.end()) {
            Buffer reopened;
            reopened.id = id;
            reopened.server = context->server;
            reopened.target = context->target;
            reopened.title = context->title;
            reopened.kind = context->kind;
            reopened.topic = context->topic;
            reopened.setConversationNotificationLevel(context->conversationNotificationLevel());
            reopened.readMarker = context->readMarker;
            reopened.archived = context->archived;
            if (savingAllowed_)
                storage_.seedChatActivity(reopened);
            live = model.buffers.emplace(id, std::move(reopened)).first;
        }
        auto &target = live->second;
        // Keep the live document (draft, nick state and pending rows) intact.
        map<string, Message> rows;
        for (auto &row : history)
            rows.emplace(row.id, std::move(row));
        auto overlay = [&](const Message &liveRow) {
            auto row = liveRow;
            if (auto old = rows.find(row.id); old != rows.end()) {
                row.storageSequence = old->second.storageSequence;
                row.orderingTimestamp = old->second.orderingTimestamp;
                row.historyOrder = old->second.historyOrder;
            }
            rows[row.id] = std::move(row);
        };
        if (const auto unsaved = unsavedSources_.find(id); unsaved != unsavedSources_.end())
            for (const auto &row : unsaved->second.messages)
                overlay(row);
        for (const auto &row : target.messages)
            overlay(row);
        overlay(selected);
        messageCount_ -= target.messages.size();
        target.messages.clear();
        for (auto &[key, row] : rows)
            target.messages.push_back(std::move(row));
        std::stable_sort(
            target.messages.begin(), target.messages.end(), [](const auto &a, const auto &b) {
                const auto at = a.orderingTimestamp > 0 ? a.orderingTimestamp : a.timestamp;
                const auto bt = b.orderingTimestamp > 0 ? b.orderingTimestamp : b.timestamp;
                if (at != bt)
                    return at < bt;
                if (markerFraction(a.time) != markerFraction(b.time))
                    return markerFraction(a.time) < markerFraction(b.time);
                if (historyRank(a) != historyRank(b))
                    return historyRank(a) < historyRank(b);
                if (a.storageSequence != b.storageSequence)
                    return a.storageSequence < b.storageSequence;
                return a.id < b.id;
            });
        messageCount_ += target.messages.size();
        target.sourceMessageIndex.clear();
        for (size_t i = 0; i < target.messages.size(); ++i)
            target.sourceMessageIndex.emplace(target.messages[i].id, i);
        reviseMessages(target);
        activate();
    } catch (const std::exception &error) {
        report(error.what());
    }
}

void Application::trim() {
    const auto limit = static_cast<size_t>(std::clamp(model.settings.maxMessages, 1, 100000));
    set<string> changed;
    if (model.now - lastPrune_ >= 30) {
        lastPrune_ = model.now;
        const auto wall = epoch();
        const auto cutoff =
            wall - static_cast<int64_t>(std::max(0, model.settings.retentionDays)) * 86400;
        if (model.settings.retentionDays > 0)
            for (auto &[id, b] : model.buffers) {
                if (b.kind == "search" || b.kind == "mentions" || b.kind == "summary")
                    continue;
                auto removed = std::erase_if(b.messages, [&](const auto &m) {
                    const auto at = m.orderingTimestamp > 0 ? m.orderingTimestamp : m.timestamp;
                    if (at <= 0 || at >= cutoff || localOutboxDraft(m) ||
                        (m.pending && m.label.starts_with(outboxLabelPrefix)))
                        return false;
                    pending_.erase(id + "\n" + m.id);
                    if (auto source = unsavedSources_.find(id); source != unsavedSources_.end())
                        std::erase_if(source->second.messages,
                                      [&](const auto &row) { return row.id == m.id; });
                    return true;
                });
                messageCount_ -= removed;
                if (removed) {
                    reviseMessages(b);
                    changed.insert(id);
                }
            }
        std::erase_if(activity_, [&](const auto &item) {
            return item.second.empty() || item.second.back() < wall - 7 * 86400;
        });
    }
    while (messageCount_ > limit) {
        Buffer *oldest = nullptr;
        std::deque<Message>::iterator oldestRow;
        int64_t when = std::numeric_limits<int64_t>::max();
        for (auto &[id, b] : model.buffers)
            if (b.kind != "search" && b.kind != "mentions" && b.kind != "summary" &&
                !b.messages.empty() &&
                !(searchJump_ && searchJump_->sourceBuffer == id) &&
                !(model.pendingSourceJump.buffer == id && model.now <= sourceJumpProtectedUntil_)) {
                const auto eligible = std::ranges::find_if(b.messages, [](const auto &row) {
                    return !localOutboxDraft(row) &&
                           !(row.pending && row.label.starts_with(outboxLabelPrefix));
                });
                if (eligible != b.messages.end() && (!oldest || eligible->timestamp < when)) {
                    oldest = &b;
                    oldestRow = eligible;
                    when = eligible->timestamp;
                }
            }
        if (!oldest)
            break;
        if (changed.insert(oldest->id).second)
            reviseMessages(*oldest);
        pending_.erase(oldest->id + "\n" + oldestRow->id);
        if (auto source = unsavedSources_.find(oldest->id); source != unsavedSources_.end())
            std::erase_if(source->second.messages,
                          [&](const auto &row) { return row.id == oldestRow->id; });
        oldest->messages.erase(oldestRow);
        --messageCount_;
    }
    for (const auto &id : changed)
        recount(model.buffers.at(id));
    while (activity_.size() > limit) {
        auto oldest =
            std::min_element(activity_.begin(), activity_.end(), [](const auto &a, const auto &b) {
                return a.second.back() < b.second.back();
            });
        activity_.erase(oldest);
    }
}
bool Application::save() {
    lastSave_ = model.now;
    if (localResetInProgress_)
        return false;
    if (!savingAllowed_) {
        model.status =
            "Configuration errors must be fixed before saving; original files are unchanged";
        return false;
    }
    try {
        if (!dccTasks_.empty())
            for (const auto &[name, network] : model.networks)
                if (usesNetworkProxy(model, name)) invalidateDcc(name);
        for (auto queued = queuedSends_.begin(); queued != queuedSends_.end();) {
            auto *b = findBuffer(queued->second.buffer);
            if (!b) {
                queued = queuedSends_.erase(queued);
                continue;
            }
            if (queued->second.recovered) {
                storage_.recoverSend(*b, queued->first);
                queued = queuedSends_.erase(queued);
                continue;
            }
            if (queued->second.complete && queued->second.parts &&
                queued->second.confirmed.size() == queued->second.parts) {
                for (auto &message : b->messages)
                    if (message.own && submissionPart(message.label, queued->first))
                        storage_.update(b->id, message, {}, 0, true, nullptr,
                                        &message.storageSequence, &message.historyOrder);
                storage_.recoverSend(*b, queued->first);
                queued = queuedSends_.erase(queued);
                continue;
            }
            if (queued->second.complete && !queued->second.preserveRaw) {
                Message *last = nullptr;
                size_t parts = 0;
                for (auto &m : b->messages)
                    if (m.own && submissionPart(m.label, queued->first)) {
                        storage_.update(b->id, m, {}, 0, queued->second.confirmed.contains(m.label),
                                        nullptr, &m.storageSequence, &m.historyOrder);
                        last = &m;
                        ++parts;
                    }
                if (last && parts == queued->second.parts &&
                    storage_.update(b->id, *last, queued->first, queued->second.parts, false,
                                    nullptr, &last->storageSequence, &last->historyOrder)) {
                    queued = queuedSends_.erase(queued);
                    continue;
                }
            }
            ++queued;
        }
        for (auto source = unsavedSources_.begin(); source != unsavedSources_.end();) {
            vector<const Message *> savedRows;
            savedRows.reserve(source->second.messages.size());
            for (auto &row : source->second.messages) {
                const bool replay = row.history && !row.presence && !row.deleted &&
                                    !storage_.message(source->first, row.id).has_value();
                storage_.update(source->first, row, {}, 0, row.sendStatus == SendStatus::Confirmed,
                                &source->second, &row.storageSequence, &row.historyOrder);
                if (replay)
                    if (auto live = model.buffers.find(source->first); live != model.buffers.end())
                        live->second.chatReplaySequences.insert(row.storageSequence);
                savedRows.push_back(&row);
            }
            // Index retry metadata only; transcript chronology never depends on opaque IDs.
            std::sort(savedRows.begin(), savedRows.end(),
                      [](const auto *a, const auto *b) { return a->id < b->id; });
            if (auto live = model.buffers.find(source->first); live != model.buffers.end())
                for (auto &row : live->second.messages) {
                    const auto stored = std::lower_bound(
                        savedRows.begin(), savedRows.end(), row.id,
                        [](const auto *saved, const string &id) { return saved->id < id; });
                    if (stored != savedRows.end() && (*stored)->id == row.id) {
                        row.storageSequence = (*stored)->storageSequence;
                        row.historyOrder = (*stored)->historyOrder;
                    }
                }
            source = unsavedSources_.erase(source);
        }
        storage_.save(model);
        vector<string> proxyChanged;
        for (const auto &profile : model.servers) {
            const auto *connection = client(profile.name);
            if (!connection)
                continue;
            const auto parent = std::ranges::find(model.servers, profile.sojuParent,
                                                  &ServerConfig::name);
            const auto &endpoint = parent != model.servers.end() ? *parent : profile;
            if (!connection->matchesProxy(endpoint.proxy))
                proxyChanged.push_back(profile.name);
        }
        for (const auto &name : proxyChanged)
            if (client(name)) {
                disconnect(name);
                report("Proxy settings changed. Reconnect to use the new route.", name);
            }
        if (model.firstRun && model.servers.empty() && !model.identities.empty()) {
            storage_.saveProfiles(model);
            model.firstRun = false;
        }
        storage_.prune(model.settings);
        for (auto &[id, value] : model.buffers)
            if (value.kind != "summary")
                storage_.loadHistoryState(value);
        storage_.takeHistoryInvalidations();
        rememberProfilePublication();
        return true;
    } catch (const std::exception &e) {
        report(e.what());
        return false;
    }
}
void Application::reduceClientEvent(const Event &event) {
    try {
        reduce(event);
    } catch (const std::exception &error) {
        report(error.what(), event.server);
    }
}
bool Application::drainClients(EventClock::time_point deadline, bool foreground) {
    const auto replayDeferred = [&] {
        Event end = std::move(*deferredHistoryEnd_);
        deferredHistoryEnd_.reset();
        reduceClientEvent(end);
    };
    const bool localSend = foreground && std::ranges::any_of(model.actions, [](const auto &action) {
                               return action.attributes.contains("local-submission");
                           });
    bool polled = false, admitted = false;
    while (EventClock::now() < deadline) {
        if (!foreground && deferredHistoryEnd_) {
            replayDeferred();
            continue;
        }
        if (clientEvents_.empty()) {
            if (polled)
                break;
            polled = true;
            for (const auto &[server, connection] : clients_) {
                auto incoming = connection->poll();
                if (!incoming.empty())
                    clientEvents_.emplace(server, ClientEvents{std::move(incoming)});
            }
            if (clientEvents_.empty())
                break;
        }
        auto current = clientEvents_.begin();
        auto &batch = current->second;
        const auto &next = batch.events[batch.next];
        if (deferredHistoryEnd_) {
            const auto submission = next.tags.find("submission");
            const auto send =
                submission != next.tags.end() && next.own && !next.history && flag(next, "pending")
                    ? queuedSends_.find(submission->second)
                    : queuedSends_.end();
            const auto *room =
                send != queuedSends_.end() ? findBuffer(send->second.buffer) : nullptr;
            const auto page = historyPages_.find(historyOwner(*deferredHistoryEnd_));
            if (!room || room->server != next.server || page == historyPages_.end() ||
                page->second.buffer == room->id || page->second.buffer == model.activeBuffer) {
                if (admitted && model.actions.empty())
                    break;
                replayDeferred();
                continue;
            }
            admitted = true;
        }
        bool defer = false;
        if (foreground && !deferredHistoryEnd_ && next.type == "history_end" &&
            !next.tags.contains("error") && !flag(next, "cancelled")) {
            const auto page = historyPages_.find(historyOwner(next));
            defer = page != historyPages_.end() && !page->second.buffer.empty() &&
                    (localSend || page->second.buffer != model.activeBuffer) &&
                    page->second.request.direction != HistoryDirection::Around;
        }
        Event event = std::move(batch.events[batch.next++]);
        if (batch.next == batch.events.size())
            clientEvents_.erase(current);
        if (defer) {
            deferredHistoryEnd_ = std::move(event);
            if (localSend)
                return true;
        } else
            reduceClientEvent(event);
    }
    return admitted;
}
void Application::tick(double now, bool foreground) {
    model.effects.clear();
    model.now = now;
    auto &tools = model.channelTools;
    if (tools.open) {
        const auto source = findBuffer(tools.buffer);
        if (!source || !source->joined || source->server != tools.server ||
            model.networks[tools.server].state != "Ready" ||
            model.networks[tools.server].sessionGeneration != tools.sessionGeneration) {
            invalidateChannelTools("Channel is no longer joined on this connection");
            tools.open = false;
        }
    }
    const auto expireQuery = [&](const string &id) {
        const auto request = commandOrigins_.find(id);
        if (request == commandOrigins_.end() || model.now - request->second.started >= 120)
            finishChannelQuery(id, "Channel query timed out");
    };
    if (tools.modesLoading)
        expireQuery(tools.modesRequest);
    for (const auto &list : tools.lists)
        if (list.loading)
            expireQuery(list.request);
    if (model.channelDirectory.loading)
        expireQuery(model.channelDirectory.request);
    if (model.whoisProfile.loading) {
        const auto request = commandOrigins_.find(model.whoisProfile.requestId);
        if (request == commandOrigins_.end() || model.now - request->second.started >= 120)
            finishWhois("WHOIS response timed out");
        else if (model.whoisProfile.sessionGeneration !=
                 model.networks[model.whoisProfile.server].sessionGeneration)
            finishWhois("Connection changed before WHOIS completed");
    }
    std::erase_if(commandOrigins_,
                  [&](const auto &item) { return model.now - item.second.started >= 120; });
    if (foolRules_ != model.settings.foolRules || foolUnread_ != model.settings.foolUnread ||
        foolDisplay_ != model.settings.foolDisplay || bufferFools_ != model.settings.bufferFools) {
        foolRules_ = model.settings.foolRules;
        foolDisplay_ = model.settings.foolDisplay;
        bufferFools_ = model.settings.bufferFools;
        foolUnread_ = model.settings.foolUnread;
        // Policy changes recompute from retained rows and existing read markers;
        // they never mark unrelated conversations read.
        for (auto &[id, b] : model.buffers) {
            recount(b);
            if (b.unread == 0)
                clearActivityStatus(id);
        }
    }
    if (typingEnabled_ && !model.settings.typingSend) {
        for (const auto &[id, b] : model.buffers)
            if (b.kind == "channel" || b.kind == "query")
                if (auto c = client(b.server))
                    try {
                        c->typing(b.target, "disabled");
                    } catch (const std::exception &e) {
                        report(e.what(), b.server);
                    }
    }
    typingEnabled_ = model.settings.typingSend;
    if (searchJump_ &&
        (model.activeBuffer != searchJump_->searchBuffer || now - searchJump_->started >= 120)) {
        const bool timedOut = now - searchJump_->started >= 120;
        const string server = searchJump_->server;
        cancelSearchJump();
        if (timedOut)
            report("History: request timed out", server);
    }
    const auto eventDeadline = EventClock::now() + std::chrono::milliseconds(4);
    const bool carriedHistory = deferredHistoryEnd_.has_value();
    foreground &= !std::exchange(deferredHistoryDue_, false);
    bool admitted = drainClients(eventDeadline, foreground);
    dispatchActions();
    if (localResetInProgress_)
        return;
    tickDcc();
    for (auto &[server, network] : model.networks)
        if (!network.firstChannel.empty() && model.now - network.firstChannelStarted >= 30) {
            network.firstChannelError =
                "No confirmation for " + network.firstChannel + ". Try again.";
            network.firstChannel.clear();
        }
    if (!admitted)
        admitted = drainClients(eventDeadline, foreground);
    deferredHistoryDue_ = deferredHistoryEnd_.has_value() && (carriedHistory || admitted);
    flushWaitingSends();
    scheduleHistory();
    updatePeers();
    updateAvatars();
    for (auto i = pending_.begin(); i != pending_.end();) {
        auto b = findBuffer(i->second.buffer);
        if (!b) {
            i = pending_.erase(i);
            continue;
        }
        auto m = std::find_if(b->messages.begin(), b->messages.end(),
                              [&](const auto &value) { return value.id == i->second.id; });
        if (m == b->messages.end()) {
            i = pending_.erase(i);
            continue;
        }
        if (now - i->second.sent >= 1 && m->pending) {
            m->pending = false;
            store(*b, *m, true);
        }
        if (now - i->second.sent > 30) {
            if (m->label.starts_with(outboxLabelPrefix) &&
                (m->sendStatus == SendStatus::Sent || m->sendStatus == SendStatus::Queued)) {
                m->pending = false;
                m->sendStatus = SendStatus::Unknown;
                ++b->messagesContentRevision;
                store(*b, *m, true);
            }
            i = pending_.erase(i);
        } else
            ++i;
    }
    for (auto &[id, b] : model.buffers) {
        std::erase_if(b.typing, [&](const auto &entry) {
            return !model.settings.typingReceive || now - entry.second > 10 ||
                   isFool(model, b.server, entry.first);
        });
    }
    std::erase_if(failedLabels_, [&](const auto &entry) { return now - entry.second > 60; });
    std::erase_if(failedSubmissions_, [&](const auto &entry) { return now - entry.second > 60; });
    for (auto i = presenceGroups_.begin(); i != presenceGroups_.end();) {
        if (now - i->second.started < 10) {
            ++i;
            continue;
        }
        if (!i->second.emitted)
            flushPresence(i->second, false);
        i = presenceGroups_.erase(i);
    }
    trim();
    if (now - lastSave_ >= 30)
        save();
    refreshMentions();
}
} // namespace blast
