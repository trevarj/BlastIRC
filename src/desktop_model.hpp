#pragma once
#include "model.hpp"
#include <bitset>
#include <memory>

namespace blast {
template <class T> using DesktopMapEdits = map<string, std::optional<T>>;
inline constexpr size_t desktopSettingsFieldCapacity = 80;

struct DesktopSettingsEdit {
    std::optional<Settings> values;
    std::bitset<desktopSettingsFieldCapacity> fields;
    DesktopMapEdits<string> workspace;
    DesktopMapEdits<MessageLayout> messageLayouts;
    DesktopMapEdits<PresenceMode> channelPresence;
    DesktopMapEdits<bool> bufferFools;
    bool empty() const;
    void apply(Settings &);
};

template <class T> struct DesktopChange {
    T before, after;
};

struct DesktopDraftEdit {
    string buffer;
    DesktopChange<string> text;
    bool sourceOfMerge = false;
};
struct DesktopInput {
    uint64_t revision = 0, renamesSeen = 0;
    bool renamesChanged = false;
    vector<Action> actions;
    DesktopSettingsEdit settings;
    std::optional<DesktopChange<vector<Identity>>> identities;
    std::optional<DesktopChange<vector<ServerConfig>>> servers;
    std::optional<string> activeBuffer, status, onboardingNetwork;
    std::optional<bool> firstRun;
    std::optional<std::optional<ConnectionSetup>> connectionSetup;
    std::optional<uint64_t> settingsSaveRequest;
    std::optional<string> dismissWhois, dismissChannelTools, dismissChannelDirectory;
    vector<DesktopDraftEdit> drafts;
    bool empty() const;
    void apply(Model &);
};

struct DesktopBufferMetadata {
    string id, server, target, title, kind, topic, readMarker, avatar, avatarPath, searchSource;
    PeerPresence peerPresence = PeerPresence::Unknown;
    string profileName;
    int64_t lastChatTimestamp = 0, lastChatSequence = 0;
    string lastChatTime;
    uint64_t messagesRevision = 0, messagesContentRevision = 0, participationRevision = 0;
    vector<Nick> nicks;
    map<string, double> typing;
    int unread = 0;
    HistorySyncState initialHistorySync = HistorySyncState::Idle;
    HistoryState historyState;
    bool loading = false, joined = false, muted = false, archived = false;
    NotificationLevel notificationOverride = NotificationLevel::Inherit;
    std::optional<MessageReadKey> readKey;
};

struct DesktopBufferPatch {
    string id;
    std::optional<DesktopBufferMetadata> metadata;
    std::optional<string> draft;
    std::optional<std::deque<Message>> messages;
    map<string, size_t> sourceIndex;
    bool append = false;
};

struct DesktopRename {
    uint64_t sequence = 0, acknowledged = 0;
    string oldId;
    DesktopBufferPatch replacement;
};

struct DesktopUpdate {
    uint64_t acknowledged = 0;
    std::shared_ptr<const Settings> settings;
    vector<Identity> identities;
    vector<ServerConfig> servers;
    map<string, Network> networks;
    string activeBuffer, status, onboardingNetwork;
    string credentialMigrationError;
    bool firstRun = true, quit = false;
    std::optional<ConnectionSetup> connectionSetup;
    uint64_t draftResetRevision = 0, preferencesResetRevision = 0, cacheResetRevision = 0;
    SettingsSaveResult settingsSaveResult;
    ReadAllResult readAllResult;
    std::optional<ChatSummaryHistory> chatSummaryHistory;
    uint64_t chatSummaryResetRevision = 0;
    WhoisProfile whoisProfile;
    std::optional<ChannelToolsState> channelTools;
    ChannelDirectoryState channelDirectory;
    std::shared_ptr<const DccPanel> dcc;
    SourceJumpRequest pendingSourceJump;
    vector<Event> effects;
    vector<DesktopRename> renames;
    vector<DesktopBufferPatch> buffers, mentionSources;
    vector<string> removedBuffers, removedMentionSources;
};

template <class T> struct DesktopField {
    T observed{};
    uint64_t revision = 0;
    bool collect(const T &, uint64_t);
    void receive(T &, T, uint64_t);
};

class DesktopFrontend {
  public:
    DesktopInput collect(Model &);
    void apply(Model &, DesktopUpdate &&);

  private:
    uint64_t revision_ = 0, renamesSeen_ = 0, renamesSent_ = 0;
    std::shared_ptr<const Settings> sharedSettings_;
    Settings observedSettings_;
    std::array<uint64_t, desktopSettingsFieldCapacity> settingsRevisions_{};
    map<string, uint64_t> workspaceRevisions_, layoutRevisions_, presenceRevisions_, foolRevisions_;
    DesktopField<vector<Identity>> identities_;
    DesktopField<vector<ServerConfig>> servers_;
    DesktopField<string> activeBuffer_, status_, onboardingNetwork_;
    DesktopField<bool> firstRun_{true};
    DesktopField<std::optional<ConnectionSetup>> connectionSetup_;
    DesktopField<uint64_t> settingsSaveRequest_;
    DesktopField<bool> whoisOpen_, channelToolsOpen_, channelDirectoryOpen_;
    struct Draft {
        DesktopField<string> local;
        string core;
    };
    map<string, Draft> drafts_;
    map<string, vector<uint64_t>> optimisticSends_;
};

class DesktopProjection {
  public:
    void bind(Model &);
    void apply(Model &, DesktopInput &&);
    DesktopUpdate publish(Model &, uint64_t acknowledged);

  private:
    struct BufferBaseline {
        DesktopBufferMetadata metadata;
        string frontId, frontLabel, draft;
        int64_t frontSequence = 0;
        double frontArrival = 0;
        size_t size = 0;
    };
    static std::optional<DesktopBufferPatch> projectBuffer(const string &, const Buffer &,
                                                           map<string, BufferBaseline> &,
                                                           bool invalidate = false);
    static void projectBuffers(const map<string, Buffer> &, map<string, BufferBaseline> &,
                               vector<DesktopBufferPatch> &, vector<string> &);
    map<string, BufferBaseline> buffers_, mentionSources_;
    std::optional<uint64_t> mentionSourcesRevision_;
    std::optional<std::array<uint64_t, 3>> channelToolsStamp_;
    std::shared_ptr<const Settings> settings_;
    std::shared_ptr<const DccPanel> dcc_;
    uint64_t renameSequence_ = 0, appliedRevision_ = 0;
    vector<DesktopRename> renames_;
    struct RenameRoute {
        uint64_t sequence;
        string oldId, newId;
        bool merged;
    };
    std::deque<RenameRoute> renameRoutes_;
    bool renameMerges_ = false;
};
} // namespace blast
