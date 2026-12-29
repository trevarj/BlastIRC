#pragma once
#include "chat_summary_data.hpp"
#include "irc/protocol.hpp"
#include "sidebar_settings.hpp"
#include "upload.hpp"
#include "irc/proxy.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace blast {
using std::map;
using std::set;
using std::string;
using std::vector;
enum class FxLevel { Off, Subtle, Full };
enum class SendMotion { None, Flight, Rise, Pop, Slide, IonBreach };
enum class SendReveal { None, Fade };
enum class FoolDisplay { Minimized, Blurred, Dimmed, Hidden, Shown };
struct FoolRule {
    string nick;
    string server{};
    std::optional<FoolDisplay> display{};
    bool operator==(const FoolRule &) const = default;
};
enum class PreviewMode { Off, Click, Automatic };
enum class PresenceMode { All, Smart, Hidden, Global };
enum class MessageLayout { Bubbles, Irc, Stacked };
enum class SidebarMode { Expanded, Compact, Hidden };
enum class TypedFormatting { Off, Markdown, All };
inline constexpr std::array<std::string_view, 3> typedFormattingNames{"off", "markdown", "all"};
constexpr SidebarMode nextSidebarMode(SidebarMode mode) {
    switch (mode) {
    case SidebarMode::Expanded:
        return SidebarMode::Compact;
    case SidebarMode::Compact:
        return SidebarMode::Hidden;
    case SidebarMode::Hidden:
        return SidebarMode::Expanded;
    }
    return SidebarMode::Hidden;
}
constexpr std::string_view sidebarModeToken(SidebarMode mode) {
    switch (mode) {
    case SidebarMode::Expanded:
        return "expanded";
    case SidebarMode::Compact:
        return "compact";
    case SidebarMode::Hidden:
        return "hidden";
    }
    return {};
}
struct Identity {
    string name = "default", nick = "blastirc", username = "blastirc", realname = "BlastIRC";
    string password, certificate, key;
    string passwordRef;
    vector<string> backupNicks{};
};
struct TlsCertificate {
    string host;
    int port = 0;
    string sha256;
    bool matches(std::string_view address, int service) const {
        return host == address && port == service;
    }
};
struct ServerConfig {
    string name = "Libera", host = "irc.libera.chat";
    string alias, avatar;
    int port = 6697;
    bool tls = true;
    string identity = "default", sasl, password, bouncer = "none";
    vector<string> channels;
    bool sojuAccount = false, sojuEnabled = true;
    string sojuParent, sojuNetworkId, sojuTrustedFileHost;
    std::optional<TlsCertificate> trustedCertificate{};
    std::optional<irc::ProxyConfig> proxy{};
    string passwordRef;
    map<string, string> profile{};
    string profileConsent{};
};
struct ConnectionSetup {
    ServerConfig server;
    std::optional<Identity> identity;
};
enum class LocalData { ChatHistory, ServerLogs, Drafts, Connections, Preferences, Cache, All };
enum class CueSound { Soft, Clear, Bubble, WoodTap, Marimba, Chime };
inline constexpr std::pair<const char *, const char *> cueSoundOptions[] = {
    {"soft", "Felt Relay"},   {"clear", "Clear"},     {"bubble", "Bubble"},
    {"wood-tap", "Wood Tap"}, {"marimba", "Marimba"}, {"chime", "Chime"},
};
static_assert(std::size(cueSoundOptions) == std::size_t(CueSound::Chime) + 1);
inline constexpr std::array<std::string_view, 3> chatSoundEvents{"message", "send", "mention"};
inline constexpr std::array<std::string_view, 15> soundEvents{
    "action", "ban",  "disconnect", "join",     "kick",   "mention", "message", "netsplit",
    "notice", "part", "quit",       "reaction", "redact", "send",    "unread",
};
inline bool hasCueSoundChoice(std::string_view event) {
    return std::ranges::find(soundEvents, event) != soundEvents.end();
}
inline bool hasClearCueSound(std::string_view event) {
    return std::ranges::find(chatSoundEvents, event) != chatSoundEvents.end();
}
struct Cue {
    bool enabled = true;
    float volume = .5f, pitch = 1.f;
    CueSound sound = CueSound::Soft;
};
// Ordered like Input::CaretTrailStyle.
inline constexpr std::array<std::string_view, 7> cursorTrailStyleIds{
    "classic", "motion-blur", "blaze", "lightning", "railgun", "torpedo", "pixiedust"};
inline constexpr int cursorSmoothBlinkMinMs = 200, cursorSmoothBlinkMaxMs = 5000;
inline constexpr int messageSpacingMin = -3, messageSpacingMax = 24;
struct ChatDateFormat {
    std::string_view id, label;
    const char *pattern;
};
inline constexpr ChatDateFormat chatDateFormats[] = {
    {"long", "Weekday, Month Day, Year", "%A, %B %e, %Y"},
    {"iso", "Year-Month-Day", "%Y-%m-%d"},
    {"day-first", "Day/Month/Year", "%d/%m/%Y"},
    {"month-first", "Month/Day/Year", "%m/%d/%Y"},
};
struct ChatAppearance {
    int spacing = 0;
    bool twelveHour = false, seconds = false;
    string dateFormat = "long";
    bool operator==(const ChatAppearance &) const = default;
};

enum class NotificationLevel {
    Inherit = 0, Muted = 1, All = 2, Highlights = 3, Silent = 4, Direct = 5
};
inline constexpr std::array notificationLevels{
    NotificationLevel::Direct, NotificationLevel::All, NotificationLevel::Highlights,
    NotificationLevel::Silent, NotificationLevel::Muted};
inline constexpr std::string_view notificationName(NotificationLevel level) {
    switch (level) {
    case NotificationLevel::All: return "All";
    case NotificationLevel::Highlights: return "Highlights";
    case NotificationLevel::Silent: return "Silent";
    case NotificationLevel::Muted: return "Muted";
    case NotificationLevel::Direct: return "DMs and highlights";
    case NotificationLevel::Inherit: return "Use network default";
    }
    return {};
}
inline std::optional<NotificationLevel> notificationLevel(std::string_view name) {
    for (auto level : notificationLevels)
        if (notificationName(level) == name)
            return level;
    return {};
}
inline bool permitsNotification(NotificationLevel level, bool highlight, bool direct) {
    return level == NotificationLevel::All ||
           (level == NotificationLevel::Direct && (direct || highlight)) ||
           (level == NotificationLevel::Highlights && highlight);
}
struct HighlightRule {
    string phrase, exception, network, target;
    bool operator==(const HighlightRule &) const = default;
};
struct NotificationSettings {
    map<string, NotificationLevel> networks;
    vector<HighlightRule> rules;
    bool operator==(const NotificationSettings &) const = default;
};
inline constexpr size_t recentInsertTextLimit = 8;
inline bool validInsertTextId(std::string_view id) {
    if (id.starts_with("U+")) {
        id.remove_prefix(2);
        if (id.size() < 4 || id.size() > 6 || (id.size() > 4 && id.front() == '0'))
            return false;
        constexpr std::string_view hex = "0123456789ABCDEF";
        uint32_t codepoint = 0;
        for (char c : id) {
            const auto digit = hex.find(c);
            if (digit == hex.npos)
                return false;
            codepoint = codepoint * 16 + static_cast<uint32_t>(digit);
        }
        return codepoint <= 0x10FFFF && (codepoint < 0xD800 || codepoint > 0xDFFF);
    }
    return id.size() >= 3 && id.size() <= 64 && id.front() == ':' && id.back() == ':' &&
           std::ranges::all_of(id.substr(1, id.size() - 2), [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
           });
}
struct ChatSummarySettings {
    static constexpr int minMessages = 1, maxMessages = 2000;
    string command, model, workDirectory;
    int messageCount = maxMessages;
    bool operator==(const ChatSummarySettings &) const = default;
};
struct Settings {
    UploadConfig uploads;
    NotificationSettings notifications;
    ChatSummarySettings chatSummary;
    FxLevel fx = FxLevel::Subtle;
    SendMotion sendMotion = SendMotion::Flight;
    SendReveal sendReveal = SendReveal::None;
    SendMotion incomingMotion = SendMotion::Pop;
    SendReveal incomingReveal = SendReveal::None;
    float incomingDurationMs = 280.f;
    FoolDisplay foolDisplay = FoolDisplay::Minimized;
    bool foolUnread = false;
    int messageWrapColumns = 80;
    PreviewMode linkPreviews = PreviewMode::Click, imagePreviews = PreviewMode::Click,
                mediaPreviews = PreviewMode::Click;
    int previewMaxHeight = 120, previewMediaMaxMiB = 64, previewMediaMaxSeconds = 600;
    bool previewAllowLocal = false;
    PresenceMode presence = PresenceMode::Smart;
    int idleAwayMinutes = 0;
    bool checkReleases = false;
    bool showTrayIcon = true, activityPreviews = false;
    float opacity = 1.f, scale = 1.f, messageScale = 1.f, masterVolume = .5f, gravity = 80.f,
          drag = 1.f, shake = 1.f;
    bool reducedMotion = false, sound = true, typingSend = true, typingReceive = true;
    bool timestamps = true, avatars = true, transparency = false;
    ChatAppearance chatAppearance;
    bool backgroundBlur = false;
    int retentionDays = 30, maxMessages = 100000;
    string uiFont, messageFont, nickPalette = "THEME", avatarStyle = "sprite";
    int uiFontWeight = 400, messageFontWeight = 400;
    string themeSource = "auto", pitchVariation = "natural";
    bool spellcheck = true;
    string spellcheckLanguage = "auto";
    vector<string> spellcheckDictionaryPaths;
    bool wordPrediction = false;
    TypedFormatting typedFormatting = TypedFormatting::Off;
    bool typingSounds = false;
    static constexpr int typingPitchLimit = 6;
    int typingPitch = 0;
    string cursorShape = "line", cursorBlink = "step";
    int cursorSmoothBlinkMs = 1500;
    bool cursorTrail = false;
    string cursorTrailStyle = "classic";
    SidebarMode peopleMode = SidebarMode::Hidden;
    map<string, Cue> cues;
    map<string, string> bindings, nickColors, workspace;
    set<string> friends;
    vector<FoolRule> foolRules;
    MessageLayout channelMessageLayout = MessageLayout::Stacked;
    MessageLayout directMessageLayout = MessageLayout::Bubbles;
    map<string, MessageLayout> messageLayouts;
    vector<string> pinnedBuffers; // Full buffer IDs, newest pin first.
    vector<string> recentInsertText; // Stable IDs, newest first.
    SidebarSettings sidebar;
    map<string, PresenceMode> channelPresence;
    map<string, bool> bufferFools;
};
inline PresenceMode effectivePresenceMode(const Settings &settings, const string &bufferId,
                                          const string &target) {
    auto mode = settings.channelPresence.find(bufferId);
    if (mode == settings.channelPresence.end())
        mode = settings.channelPresence.find(target);
    return mode == settings.channelPresence.end() || mode->second == PresenceMode::Global
               ? settings.presence
               : mode->second;
}
inline std::optional<bool> foolBufferOverride(const Settings &settings, const string &bufferId,
                                              const string &target) {
    auto found = settings.bufferFools.find(bufferId);
    if (found == settings.bufferFools.end())
        found = settings.bufferFools.find(target);
    return found == settings.bufferFools.end() ? std::nullopt : std::optional(found->second);
}
// Shared ingestion/backfill classifier; case mapping follows the source network.
bool actualNickMention(std::string_view text, std::string_view nick, std::string_view caseMapping);
inline constexpr const char *GlobalMentionsBufferId = "!global-mentions";
inline constexpr const char *GlobalSearchBufferId = "!global-search";
inline constexpr const char *BookmarksBufferId = "!bookmarks";
inline constexpr const char *ChatSummariesBufferId = "!chat-summaries";
struct CollectionFilter {
    string text, server, target, sender;
    bool operator==(const CollectionFilter &) const = default;
};
enum class Collection { Search, Bookmarks, Reactions };
// Sent means the full IRC frame was written, not delivered or read by a recipient.
enum class SendStatus { None, Queued, Sent, Confirmed, Unknown, Waiting, Failed };
inline constexpr std::string_view outboxLabelPrefix = "local:outbox:";
enum class ActivityKind { None, Join, Part, Quit, Nick };
struct SendHandoff {
    uint64_t pane = 0;
    bool operator==(const SendHandoff &) const = default;
};
enum class PreviewOrigin { Legacy, Excluded, Chat };

struct Message {
    string id, nick, text, time, reply, label, activityTarget;
    string sourceBuffer, sourceId, sourceServer, sourceTarget;
    string reactionActor, reactionEmoji;
    string mentionNick;
    int64_t storageSequence = 0;
    int64_t orderingTimestamp = 0;
    // Durable tie ordering within one server timestamp; never an activity/identity sequence.
    int64_t historyOrder = -1;
    int64_t timestamp = 0;
    double arrival = 0;
    SendStatus sendStatus = SendStatus::None;
    ActivityKind activity = ActivityKind::None;
    bool own = false, history = false, pending = false, deleted = false, mention = false,
         action = false, presence = false, timestampFromHistory = false;
    bool liveChat = false; // Runtime only: first admission of a peer PRIVMSG or /me, not NOTICE.
    bool outboxStoreBlocked = false;
    PreviewOrigin previewOrigin = PreviewOrigin::Excluded;
    map<string, vector<string>> reactions;
    std::optional<SendHandoff> handoff{};
    bool operator==(const Message &) const = default;
};
using MessageReadKey = std::tuple<int64_t, int64_t, int64_t, int64_t>;
using MessageReadPosition = std::pair<MessageReadKey, size_t>;
inline MessageReadKey messageReadKey(const Message &row) {
    constexpr auto last = std::numeric_limits<int64_t>::max();
    const auto time = irc::parseTimestampParts(row.time);
    const auto timestamp = row.orderingTimestamp > 0 ? row.orderingTimestamp : row.timestamp;
    return {timestamp > 0 ? timestamp : time ? time->seconds : 0,
            time ? time->nanoseconds : 0, row.historyOrder < 0 ? last : row.historyOrder,
            row.storageSequence > 0 ? row.storageSequence : last};
}
struct Nick {
    string name, account, prefix;
    bool away = false;
    double arrived = 0;
};
struct ChatActivityKey {
    int64_t timestamp = 0, sequence = 0;
    string time;
};
struct HistoryCursor {
    string id, time;
    bool operator==(const HistoryCursor &) const = default;
};
struct HistoryGap {
    int64_t id = 0;
    HistoryCursor older, newer;
    bool unavailable = false;
};
struct HistoryState {
    HistoryCursor oldest, newest;
    bool beginning = false;
    vector<HistoryGap> gaps;
};
struct HistoryDiscovery {
    string watermark, backfillUpper;
    bool backfillComplete = false;
};
enum class HistorySyncState { Idle, Queued, Loading };
enum class PeerPresence { Unknown, Online, Away, Offline };
inline constexpr const char *profileKeys[] = {"avatar", "display-name", "color", "timezone"};
struct Buffer {
    string id, server, target, title, kind = "channel", draft, topic, readMarker;
    std::optional<MessageReadKey> readKey;
    PeerPresence peerPresence = PeerPresence::Unknown;
    string profileName;
    // Live avatar metadata and its validated private cache file; never persisted.
    string avatar, avatarPath;
    // Runtime origin for repeating a search from this network's result buffer.
    string searchSource;
    int64_t lastChatTimestamp = 0, lastChatSequence = 0;
    string lastChatTime;
    // Newly received replay rows are excluded only during live-session repairs.
    set<int64_t> chatReplaySequences;
    string lastChatId;
    // Historical own confirmations may replace a row without changing its live activity key.
    map<string, ChatActivityKey> replayChatKeys;
    std::deque<Message> messages;
    // Runtime lookup cache rebuilt with the retained mention snapshot.
    map<string, size_t> sourceMessageIndex;
    // Non-append identity/order token; genuine tail appends leave it unchanged.
    uint64_t messagesRevision = 0;
    uint64_t messagesContentRevision = 0;
    // Transient Smart-presence invalidation when raw participation evidence changes.
    uint64_t participationRevision = 0;
    vector<Nick> nicks;
    map<string, double> typing;
    int unread = 0;
    HistorySyncState initialHistorySync = HistorySyncState::Idle; // Runtime only.
    HistoryState historyState;
    bool loading = false, joined = false;
    bool muted = false, archived = false;
    NotificationLevel notificationOverride = NotificationLevel::Inherit;
    NotificationLevel conversationNotificationLevel() const {
        return muted ? NotificationLevel::Muted : notificationOverride;
    }
    void setConversationNotificationLevel(NotificationLevel level) {
        muted = level == NotificationLevel::Muted;
        notificationOverride = muted ? NotificationLevel::Inherit : level;
    }
};
inline bool inReadAllScope(const Buffer &buffer) {
    return buffer.kind != "search" && buffer.kind != "mentions" && buffer.kind != "summary";
}
inline std::optional<MessageReadPosition> loadedMessageReadPosition(const Buffer &buffer,
                                                                    std::string_view marker) {
    constexpr auto last = std::numeric_limits<int64_t>::max();
    if (const auto time = irc::parseTimestampParts(marker))
        return MessageReadPosition{{time->seconds, time->nanoseconds, last, last},
                                   std::numeric_limits<size_t>::max()};
    if (marker.empty())
        return {};
    auto row = std::ranges::find(buffer.messages, marker, &Message::id);
    if (row == buffer.messages.end() && marker.starts_with("local:"))
        row = std::ranges::find(buffer.messages, marker.substr(6), &Message::id);
    if (row == buffer.messages.end())
        return {};
    return MessageReadPosition{messageReadKey(*row),
                               static_cast<size_t>(row - buffer.messages.begin())};
}

inline bool afterMessageReadPosition(const Message &row, size_t index,
                                     const MessageReadPosition &position) {
    return MessageReadPosition{messageReadKey(row), index} > position;
}

inline NotificationLevel networkNotificationLevel(const Settings &settings, const string &server) {
    const auto found = settings.notifications.networks.find(server);
    return found == settings.notifications.networks.end() ? NotificationLevel::Direct : found->second;
}
inline NotificationLevel effectiveNotificationLevel(const Settings &settings, const Buffer &buffer) {
    const auto level = buffer.conversationNotificationLevel();
    return level == NotificationLevel::Inherit ? networkNotificationLevel(settings, buffer.server)
                                                : level;
}
inline int visibleUnreadCount(const Settings &settings, const Buffer &buffer) {
    return effectiveNotificationLevel(settings, buffer) == NotificationLevel::Muted ? 0
                                                                                     : buffer.unread;
}
inline MessageLayout defaultMessageLayout(const Settings &settings, const Buffer &buffer) {
    return buffer.kind == "channel" ? settings.channelMessageLayout : settings.directMessageLayout;
}
inline bool isHistoryWindowMessage(const Message &message) {
    return !message.presence &&
           !(message.own && (message.pending || message.sendStatus == SendStatus::Queued ||
                             message.sendStatus == SendStatus::Waiting ||
                             message.sendStatus == SendStatus::Failed ||
                             message.sendStatus == SendStatus::Unknown));
}
inline const Message *oldestHistoryMessage(const Buffer &buffer) {
    for (const auto &message : buffer.messages)
        if ((buffer.kind != "channel" && buffer.kind != "query") || isHistoryWindowMessage(message))
            return &message;
    return nullptr;
}
// Durable chat ordering, independent of presence, unread state, and pin rank.
inline bool chatActivityBefore(const Buffer &a, const Buffer &b) {
    if (a.lastChatTimestamp != b.lastChatTimestamp)
        return a.lastChatTimestamp > b.lastChatTimestamp;
    const auto at = irc::parseTimestampParts(a.lastChatTime);
    const auto bt = irc::parseTimestampParts(b.lastChatTime);
    const auto an = at ? at->nanoseconds : 0, bn = bt ? bt->nanoseconds : 0;
    if (an != bn)
        return an > bn;
    if (a.lastChatSequence != b.lastChatSequence)
        return a.lastChatSequence > b.lastChatSequence;
    return a.id < b.id;
}
inline void recordChatActivity(Buffer &buffer, int64_t timestamp, int64_t sequence,
                               const string &serverTime, const string &id) {
    if (buffer.kind != "channel" && buffer.kind != "query")
        return;
    const auto time = irc::parseTimestampParts(serverTime);
    const auto previous = irc::parseTimestampParts(buffer.lastChatTime);
    const auto fraction = time ? time->nanoseconds : 0;
    const auto oldFraction = previous ? previous->nanoseconds : 0;
    if (timestamp < buffer.lastChatTimestamp ||
        (timestamp == buffer.lastChatTimestamp &&
         (fraction < oldFraction ||
          (fraction == oldFraction && sequence <= buffer.lastChatSequence))))
        return;
    buffer.lastChatTimestamp = timestamp;
    buffer.lastChatSequence = sequence;
    buffer.lastChatTime = serverTime;
    buffer.lastChatId = id;
}
inline void recordChatActivity(Buffer &buffer, const Message &message) {
    if ((buffer.kind != "channel" && buffer.kind != "query") || message.presence || message.deleted)
        return;
    recordChatActivity(
        buffer, message.orderingTimestamp > 0 ? message.orderingTimestamp : message.timestamp,
        message.storageSequence, message.time, message.id);
}
struct SojuNetworkInfo {
    string id;
    map<string, string> attributes;
};
struct Network {
    string name, state = "Disconnected", nick, error, clientTagDeny;
    std::optional<TlsCertificate> certificateChallenge{};
    string firstChannel, firstChannelError;
    double firstChannelStarted = 0;
    bool retrying = false, automaticHistoryPaused = false;
    double latency = 0;
    set<string> caps;
    map<string, SojuNetworkInfo> sojuNetworks;
    bool sojuDiscoveryComplete = false, sojuMutationPending = false;
    string fileHost, sojuMutationError, sojuMutationCommand, sojuMutationId;
    string dccLocalAddress;
    uint64_t sessionGeneration = 0, transportGeneration = 0;
    bool saslAuthenticated = false;
    bool proxiedTransport = false;
    string sojuSessionKey;
    bool sojuMutationSucceeded = false;
    string caseMapping = "rfc1459";
    string channelTypes = "#&+!";
    string prefixModes = "(ov)@+";
    string channelModeTypes = "b,k,l,imnpst";
    char banExceptionMode = 'e', inviteExceptionMode = 'I';
};
inline std::string_view channelStatusModes(const Network &network) {
    const std::string_view spec = network.prefixModes;
    const auto close = spec.find(')');
    if (spec.empty() || spec.front() != '(' || close == spec.npos || close <= 1 ||
        spec.size() - close - 1 != close - 1)
        return {};
    const auto modes = spec.substr(1, close - 1);
    const auto symbols = spec.substr(close + 1);
    for (size_t i = 0; i < modes.size(); ++i)
        if (!((modes[i] >= 'a' && modes[i] <= 'z') || (modes[i] >= 'A' && modes[i] <= 'Z')) ||
            modes.find(modes[i]) != i || symbols[i] <= ' ' || symbols[i] >= '\x7f' ||
            symbols.find(symbols[i]) != i)
            return {};
    return modes;
}
inline bool channelStatusSupported(const Network &network, char mode) {
    return channelStatusModes(network).find(mode) != std::string_view::npos;
}
inline bool channelHasStatus(const Network &network, const Nick &nick, char mode) {
    const auto modes = channelStatusModes(network);
    const auto rank = modes.find(mode);
    return rank != modes.npos &&
           nick.prefix.find(network.prefixModes[modes.size() + 2 + rank]) != string::npos;
}
inline bool channelHasPrivilege(const Network &network, const Nick &nick, char mode) {
    const auto modes = channelStatusModes(network);
    const auto rank = modes.find(mode);
    if (rank == modes.npos)
        return false;
    for (size_t i = 0; i <= rank; ++i)
        if (nick.prefix.find(network.prefixModes[modes.size() + 2 + i]) != string::npos)
            return true;
    return false;
}
inline int channelModeGroup(const Network &network, char mode) {
    const std::string_view spec = network.channelModeTypes;
    int group = 0, result = -1;
    for (size_t i = 0; i < spec.size(); ++i) {
        if (spec[i] == ',') {
            if (++group > 3)
                return -1;
        } else {
            if (!((spec[i] >= 'a' && spec[i] <= 'z') || (spec[i] >= 'A' && spec[i] <= 'Z')) ||
                spec.find(spec[i]) != i)
                return -1;
            if (spec[i] == mode)
                result = group;
        }
    }
    return group == 3 ? result : -1;
}
struct ChannelListKind {
    char key;
    std::string_view name, row, end;
};
inline constexpr std::array channelListKinds{
    ChannelListKind{'b', "Bans", "367", "368"},
    ChannelListKind{'e', "Ban exceptions", "348", "349"},
    ChannelListKind{'I', "Invite exceptions", "346", "347"},
    ChannelListKind{'q', "Quiets", "728", "729"},
};
inline constexpr size_t channelListLimit = 4096;
inline constexpr size_t channelDirectoryLimit = 4096;
inline char advertisedListMode(std::string_view value, char fallback) {
    if (value.empty())
        return fallback;
    const char c = value.front();
    return value.size() == 1 && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) ? c : '\0';
}
inline char channelListMode(const Network &network, char key) {
    const char mode = key == 'e' ? network.banExceptionMode
                      : key == 'I' ? network.inviteExceptionMode
                                   : key;
    if (!mode || channelModeGroup(network, mode) != 0 || channelStatusSupported(network, mode))
        return '\0';
    if ((key == 'e' || key == 'I') &&
        (mode == 'b' || mode == 'q' || network.banExceptionMode == network.inviteExceptionMode))
        return '\0';
    return mode;
}
inline bool channelDirectoryName(const Network &network, std::string_view name) {
    return name.size() > 1 && name.size() <= 512 &&
           network.channelTypes.find(name.front()) != string::npos &&
           std::ranges::none_of(name, [](unsigned char c) {
               return c <= ' ' || c == ',' || c == ':' || c == 127;
           });
}
struct Event {
    string type, server, target, nick, text, id, time, reply, label;
    int64_t timestamp = 0;
    bool history = false, own = false;
    map<string, string> tags;
    vector<string> params;
    bool silent = false;
    string sourceBuffer{};
    bool highlight = false;
};
struct Action {
    string type, buffer, text, extra;
    uint64_t requestId = 0;
    map<string, string> attributes{};
    std::optional<UploadFileIdentity> dccFile{};
    std::optional<SendHandoff> handoff{};
};
struct SettingsSaveResult {
    uint64_t requestId = 0;
    bool success = false;
    string error;
};
struct ReadAllResult {
    uint64_t requestId = 0;
    bool success = false;
};
struct WhoisRecord {
    string nick, username, host, realName, account, server, serverInfo, away, idle, signon,
        channels;
    vector<string> details;
};
struct WhoisProfile {
    string requestId, server, target, error;
    string privateNote, privateNoteError;
    bool privateNoteAvailable = false;
    uint64_t sessionGeneration = 0, revision = 0;
    bool open = false, loading = false;
    vector<WhoisRecord> records;
    map<string, string> metadata{};
    string avatarPath{};
};
struct ChannelMask {
    string mask, setter;
    int64_t timestamp = 0;
};
struct ChannelMaskList {
    string request, error;
    bool loading = false, known = false;
    vector<ChannelMask> entries;
};
struct ChannelToolsState {
    string buffer, server, modesRequest, modesError;
    uint64_t sessionGeneration = 0, revision = 0;
    bool open = false, modesLoading = false, modesKnown = false;
    map<char, string> modes;
    std::array<ChannelMaskList, channelListKinds.size()> lists;
};
struct ChannelDirectoryEntry {
    string name, topic;
    unsigned users = 0;
};
struct ChannelDirectoryState {
    string server, request, arguments, error;
    uint64_t sessionGeneration = 0;
    bool open = false, loading = false, truncated = false;
    std::shared_ptr<const vector<ChannelDirectoryEntry>> entries;
};
enum class DccState { Offered, Waiting, AwaitingEndpoint, Running, Canceling, Failed, Canceled, Complete };
struct DccTransferView {
    string server, peer, name, address, directory, detail, tls;
    uint64_t size = 0, bytes = 0, offerRevision = 0;
    uint16_t port = 0;
    DccState state = DccState::Offered;
    bool outgoing = false, secure = false, listener = false, resumable = false;
    bool operator==(const DccTransferView &) const = default;
};
struct DccPanel {
    map<uint64_t, DccTransferView> transfers;
    string server, peer, status;
    uint64_t openRequest = 0;
    bool secure = false, passive = false;
    bool operator==(const DccPanel &) const = default;
};
struct SourceJumpRequest {
    uint64_t revision = 0;
    string buffer, message;
};
enum class TypingSound { Character, Space, DeleteCharacter, DeleteWord };
struct Model {
    vector<Identity> identities;
    vector<ServerConfig> servers;
    Settings settings;
    map<string, Buffer> buffers;
    map<string, Network> networks;
    string activeBuffer, status;
    string credentialMigrationError;
    bool firstRun = true, quit = false;
    bool backgroundBlurSupported = false;
    bool desktopActivityChanged = true;
    std::deque<string> incomingIrcLinks;
    string newerRelease;
    std::optional<ConnectionSetup> connectionSetup;
    string onboardingNetwork;
    uint64_t draftResetRevision = 0, preferencesResetRevision = 0, cacheResetRevision = 0;
    uint64_t spellcheckDictionaryRevision = 0;
    double now = 0;
    vector<Event> effects;
    std::optional<TypingSound> typingSoundPending;
    string cuePreviewPending;
    vector<Action> actions;
    uint64_t settingsSaveRequest = 0;
    SettingsSaveResult settingsSaveResult;
    ReadAllResult readAllResult;
    uint64_t chatSummaryRequest = 0; // Frontend request sequence.
    uint64_t chatSummaryResetRevision = 0; // Reject completions started before history was cleared.
    std::optional<ChatSummaryHistory> chatSummaryHistory;
    WhoisProfile whoisProfile;
    ChannelToolsState channelTools;
    ChannelDirectoryState channelDirectory;
    DccPanel dcc;
    map<string, Buffer> mentionSources;
    uint64_t mentionSourcesRevision = 0;
    SourceJumpRequest pendingSourceJump;
    // Synchronous native identity callbacks; absent in headless core clients.
    // Called before a rename, with the source intact and destination optional.
    // Observation only: do not mutate buffers or dispatch core actions here.
    std::function<void(const string &, const string &)> bufferWillRename;
    // Called after core migration, before same-tick persistence. Equal IDs mean
    // a case-only presentation change, never a document/pane replacement.
    std::function<void(const string &, const string &)> bufferRenamed;
};

inline const ServerConfig *ircLinkProfile(const Model &model, const irc::LinkDestination &link) {
    const auto host = irc::linkHostKey(link.host);
    const ServerConfig *best = nullptr;
    for (const auto &profile : model.servers) {
        if (profile.sojuAccount || !profile.sojuParent.empty() || profile.port != link.port ||
            (link.tls && !profile.tls) || irc::linkHostKey(profile.host) != host)
            continue;
        if (profile.tls && profile.trustedCertificate &&
            profile.trustedCertificate->matches(profile.host, profile.port))
            return &profile;
        if (!best || (profile.tls && !best->tls))
            best = &profile;
    }
    return best;
}
inline string profilePublicationScope(const Model &model, const ServerConfig &network) {
    if (network.sojuAccount || network.bouncer == "soju")
        return {};
    const ServerConfig *endpoint = &network;
    std::string_view upstream, upstreamPort, upstreamTls;
    if (!network.sojuParent.empty()) {
        const auto parent = std::ranges::find(model.servers, network.sojuParent, &ServerConfig::name);
        const auto live = model.networks.find(network.sojuParent);
        if (parent == model.servers.end() || live == model.networks.end())
            return {};
        const auto attached = live->second.sojuNetworks.find(network.sojuNetworkId);
        if (attached == live->second.sojuNetworks.end())
            return {};
        const auto host = attached->second.attributes.find("host");
        if (host == attached->second.attributes.end() || host->second.empty())
            return {};
        upstream = host->second;
        if (const auto port = attached->second.attributes.find("port");
            port != attached->second.attributes.end())
            upstreamPort = port->second;
        if (const auto tls = attached->second.attributes.find("tls");
            tls != attached->second.attributes.end())
            upstreamTls = tls->second;
        endpoint = &*parent;
    }
    const auto identity = std::ranges::find(model.identities, endpoint->identity, &Identity::name);
    if (identity == model.identities.end())
        return {};
    string scope;
    const string port = std::to_string(endpoint->port);
    for (const auto field : std::array<std::string_view, 14>{
             network.name, endpoint->host, port, endpoint->tls ? "tls" : "plain", network.bouncer,
             network.sojuParent, network.sojuNetworkId, upstream, upstreamPort, upstreamTls,
             endpoint->sasl, identity->name, identity->username, identity->nick})
        scope.append(std::to_string(field.size())).append(":").append(field);
    return scope;
}
inline const char *peerPresenceLabel(PeerPresence presence) {
    switch (presence) {
    case PeerPresence::Online: return "Online";
    case PeerPresence::Away: return "Away";
    case PeerPresence::Offline: return "Offline";
    default: return "Presence unknown";
    }
}
inline bool validProfileField(std::string_view key, std::string_view value) {
    if (std::ranges::find(profileKeys, key) == std::end(profileKeys) || value.size() > 2048 ||
        std::ranges::any_of(value, [](unsigned char ch) { return ch < 32 || ch == 127; }))
        return false;
    if (value.empty())
        return true;
    if (key == "display-name")
        return value.size() <= 128;
    if (key == "color")
        return (value.size() == 4 || value.size() == 7) && value.front() == '#' &&
               value.substr(1).find_first_not_of("0123456789abcdefABCDEF") == value.npos;
    if (key == "timezone")
        return value.size() <= 128 && !value.starts_with('/') && !value.ends_with('/') &&
               value.find("//") == value.npos &&
               value.find_first_not_of(
                   "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/_+-") ==
                   value.npos;
    return value.starts_with("https://");
}
// Views borrow model storage; do not retain them across model mutations.
inline std::string_view serverDisplayName(const Model &model, std::string_view key) {
    const auto profile = std::find_if(model.servers.begin(), model.servers.end(),
                                      [&](const auto &server) { return server.name == key; });
    if (profile == model.servers.end())
        return "Network";
    if (!profile->alias.empty())
        return profile->alias;
    if (profile->sojuParent.empty())
        return profile->name;
    const auto parent = model.networks.find(profile->sojuParent);
    if (parent != model.networks.end()) {
        const auto network = parent->second.sojuNetworks.find(profile->sojuNetworkId);
        if (network != parent->second.sojuNetworks.end()) {
            const auto name = network->second.attributes.find("name");
            if (name != network->second.attributes.end() && !name->second.empty())
                return name->second;
        }
    }
    return "Network";
}
inline const Message *retainedSourceMessage(const Model &model, const string &buffer,
                                            const string &id) {
    auto source = model.mentionSources.find(buffer);
    if (source != model.mentionSources.end()) {
        const auto indexed = source->second.sourceMessageIndex.find(id);
        if (indexed != source->second.sourceMessageIndex.end() &&
            indexed->second < source->second.messages.size()) {
            const auto &message = source->second.messages[indexed->second];
            if (message.id == id)
                return message.deleted ? nullptr : &message;
        }
        if (source->second.sourceMessageIndex.empty())
            for (const auto &message : source->second.messages)
                if (message.id == id)
                    return message.deleted ? nullptr : &message;
    }
    return nullptr;
}
// Prefer live state, including tombstones, over the retained-source snapshot.
inline const Message *sourceMessage(const Model &model, const string &buffer, const string &id) {
    auto live = model.buffers.find(buffer);
    if (live != model.buffers.end()) {
        const auto indexed = live->second.sourceMessageIndex.find(id);
        if (indexed != live->second.sourceMessageIndex.end() &&
            indexed->second < live->second.messages.size()) {
            const auto &message = live->second.messages[indexed->second];
            if (message.id == id)
                return message.deleted ? nullptr : &message;
        }
        for (const auto &message : live->second.messages)
            if (message.id == id)
                return message.deleted ? nullptr : &message;
    }
    return retainedSourceMessage(model, buffer, id);
}
inline const Buffer *resolveMessageSource(const Model &model, const Buffer &rowBuffer,
                                          const Message &rowMessage) {
    const bool aggregate = rowBuffer.kind == "mentions";
    if (aggregate &&
        (rowMessage.sourceBuffer.empty() || rowMessage.sourceId.empty() ||
         rowMessage.sourceServer.empty() || rowMessage.sourceTarget.empty() || rowMessage.own ||
         rowMessage.presence || rowMessage.deleted || !rowMessage.mention))
        return nullptr;
    if (!aggregate && (!rowMessage.sourceBuffer.empty() || !rowMessage.sourceId.empty() ||
                       !rowMessage.sourceServer.empty() || !rowMessage.sourceTarget.empty()))
        return nullptr;
    const auto &id = aggregate ? rowMessage.sourceBuffer : rowBuffer.id;
    const auto &messageId = aggregate ? rowMessage.sourceId : rowMessage.id;
    const auto *original = sourceMessage(model, id, messageId);
    if (!original || original->deleted || original->nick != rowMessage.nick ||
        original->text != rowMessage.text || original->reply != rowMessage.reply)
        return nullptr;
    const Buffer *context = nullptr;
    auto live = model.buffers.find(id);
    if (live != model.buffers.end() && live->second.kind != "mentions")
        context = &live->second;
    else if (auto source = model.mentionSources.find(id); source != model.mentionSources.end())
        context = &source->second;
    if (!context || (aggregate && (context->server != rowMessage.sourceServer ||
                                   context->target != rowMessage.sourceTarget ||
                                   (context->kind != "channel" && context->kind != "query") ||
                                   original->own || original->presence || !original->mention)))
        return nullptr;
    return context;
}
inline bool usesNetworkProxy(const Model &model, const string &server) {
    auto activeProxy = [&](const string &name) {
        const auto live = model.networks.find(name);
        return live != model.networks.end() && live->second.proxiedTransport;
    };
    if (activeProxy(server))
        return true;
    const auto profile = std::ranges::find(model.servers, server, &ServerConfig::name);
    if (profile == model.servers.end())
        return !server.empty();
    if (profile->proxy)
        return true;
    if (profile->sojuParent.empty())
        return false;
    const auto parent = std::ranges::find(model.servers, profile->sojuParent, &ServerConfig::name);
    return parent == model.servers.end() || parent->proxy || activeProxy(profile->sojuParent);
}
inline bool isFriend(const Model &model, std::string_view server, std::string_view nick) {
    if (nick.empty() || model.settings.friends.empty())
        return false;
    const auto network = model.networks.find(string(server));
    const std::string_view mapping = network == model.networks.end()
                                         ? std::string_view{"rfc1459"}
                                         : std::string_view{network->second.caseMapping};
    const auto folded = irc::casefold(nick, mapping);
    return std::any_of(model.settings.friends.begin(), model.settings.friends.end(),
                       [&](const auto &entry) { return irc::casefold(entry, mapping) == folded; });
}
inline std::string_view foolCaseMapping(const Model &model, std::string_view server) {
    const auto network = model.networks.find(string(server));
    return network == model.networks.end() ? std::string_view{"rfc1459"}
                                           : std::string_view{network->second.caseMapping};
}
inline const FoolRule *findFoolRule(const Model &model, std::string_view server,
                                    std::string_view nick) {
    if (nick.empty() || model.settings.foolRules.empty())
        return nullptr;
    const auto mapping = foolCaseMapping(model, server);
    const FoolRule *scoped = nullptr, *fallback = nullptr;
    for (const auto &rule : model.settings.foolRules) {
        if (!rule.server.empty() && rule.server != server)
            continue;
        if (!irc::casefoldEqual(rule.nick, nick, mapping))
            continue;
        if (!rule.server.empty()) {
            if (rule.display == FoolDisplay::Hidden)
                return &rule;
            if (!scoped)
                scoped = &rule;
        } else if (!fallback || rule.display == FoolDisplay::Hidden)
            fallback = &rule;
    }
    return scoped ? scoped : fallback;
}
inline void setFoolRule(Model &model, FoolRule rule) {
    const auto mapping =
        rule.server.empty() ? std::string_view{"ascii"} : foolCaseMapping(model, rule.server);
    auto &rules = model.settings.foolRules;
    const auto found = std::ranges::find_if(rules, [&](const FoolRule &entry) {
        return entry.server == rule.server && irc::casefoldEqual(entry.nick, rule.nick, mapping);
    });
    if (found == rules.end())
        rules.push_back(std::move(rule));
    else
        *found = std::move(rule);
}
inline bool isFool(const Model &model, std::string_view server, std::string_view nick) {
    return findFoolRule(model, server, nick) != nullptr;
}
inline bool isAlwaysHiddenFool(const Model &model, std::string_view server, std::string_view nick) {
    const auto *rule = findFoolRule(model, server, nick);
    return rule && rule->display == FoolDisplay::Hidden;
}
inline FoolDisplay resolvedFoolDisplay(const Settings &settings, const Buffer &source,
                                       const FoolRule *rule) {
    if (!rule)
        return FoolDisplay::Shown;
    if (rule->display == FoolDisplay::Hidden)
        return FoolDisplay::Hidden;
    if (const auto override = foolBufferOverride(settings, source.id, source.target))
        return *override ? FoolDisplay::Shown : FoolDisplay::Hidden;
    return rule->display.value_or(settings.foolDisplay);
}
inline FoolDisplay effectiveFoolDisplay(const Model &model, const Buffer &source,
                                        std::string_view nick, bool own = false) {
    return resolvedFoolDisplay(model.settings, source,
                               own ? nullptr : findFoolRule(model, source.server, nick));
}
inline bool countsFoolUnread(const Model &model, const Buffer &source, std::string_view nick) {
    const auto *rule = findFoolRule(model, source.server, nick);
    return !rule || (model.settings.foolUnread &&
                     resolvedFoolDisplay(model.settings, source, rule) != FoolDisplay::Hidden);
}
inline bool countsMessageUnread(const Model &model, const Buffer &source, const Message &message) {
    return !message.own && !message.presence && countsFoolUnread(model, source, message.nick);
}
inline bool sourceBodyVisible(const Model &model, const Buffer &source, std::string_view nick,
                              bool own = false) {
    if (source.server.empty() || source.target.empty() || source.target == "*server*" ||
        (source.kind != "channel" && source.kind != "query"))
        return false;
    const auto policy = effectiveFoolDisplay(model, source, nick, own);
    return policy == FoolDisplay::Shown || policy == FoolDisplay::Dimmed;
}
inline bool collectionMatches(const Model &model, const CollectionFilter &filter,
                              const Buffer &source, std::string_view sender) {
    if (!filter.server.empty() && filter.server != source.server)
        return false;
    if (filter.sender.empty() && filter.target.empty())
        return true;
    const auto network = model.networks.find(source.server);
    const std::string_view mapping = network == model.networks.end()
                                         ? std::string_view{"rfc1459"}
                                         : std::string_view{network->second.caseMapping};
    const auto matches = [&](const string &value, std::string_view candidate) {
        return value.empty() || irc::casefold(value, mapping) == irc::casefold(candidate, mapping);
    };
    return matches(filter.target, source.target) && matches(filter.sender, sender);
}
} // namespace blast
