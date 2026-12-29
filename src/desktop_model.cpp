#include "desktop_model.hpp"
#include <ctime>
#include <glib.h>
#include <iterator>
#include <tuple>
#include <utility>

namespace blast {
namespace {
constexpr auto settingsFields = std::tuple{
    &Settings::uploads,
    &Settings::fx,
    &Settings::sendMotion,
    &Settings::sendReveal,
    &Settings::incomingMotion,
    &Settings::incomingReveal,
    &Settings::incomingDurationMs,
    &Settings::foolDisplay,
    &Settings::foolUnread,
    &Settings::messageWrapColumns,
    &Settings::linkPreviews,
    &Settings::imagePreviews,
    &Settings::mediaPreviews,
    &Settings::previewMaxHeight,
    &Settings::previewMediaMaxMiB,
    &Settings::previewMediaMaxSeconds,
    &Settings::previewAllowLocal,
    &Settings::presence,
    &Settings::idleAwayMinutes,
    &Settings::checkReleases,
    &Settings::showTrayIcon,
    &Settings::activityPreviews,
    &Settings::opacity,
    &Settings::scale,
    &Settings::messageScale,
    &Settings::masterVolume,
    &Settings::gravity,
    &Settings::drag,
    &Settings::shake,
    &Settings::reducedMotion,
    &Settings::sound,
    &Settings::typingSend,
    &Settings::typingReceive,
    &Settings::timestamps,
    &Settings::chatAppearance,
    &Settings::avatars,
    &Settings::transparency,
    &Settings::backgroundBlur,
    &Settings::retentionDays,
    &Settings::maxMessages,
    &Settings::uiFont,
    &Settings::messageFont,
    &Settings::nickPalette,
    &Settings::avatarStyle,
    &Settings::uiFontWeight,
    &Settings::messageFontWeight,
    &Settings::themeSource,
    &Settings::pitchVariation,
    &Settings::spellcheck,
    &Settings::spellcheckLanguage,
    &Settings::spellcheckDictionaryPaths,
    &Settings::wordPrediction,
    &Settings::typedFormatting,
    &Settings::typingSounds,
    &Settings::typingPitch,
    &Settings::cursorShape,
    &Settings::cursorBlink,
    &Settings::cursorSmoothBlinkMs,
    &Settings::cursorTrail,
    &Settings::cursorTrailStyle,
    &Settings::peopleMode,
    &Settings::cues,
    &Settings::bindings,
    &Settings::nickColors,
    &Settings::friends,
    &Settings::foolRules,
    &Settings::channelMessageLayout,
    &Settings::directMessageLayout,
    &Settings::pinnedBuffers,
    &Settings::notifications,
    &Settings::chatSummary,
};
static_assert(std::tuple_size_v<decltype(settingsFields)> <= desktopSettingsFieldCapacity);

void forSettings(auto f) {
    size_t index = 0;
    std::apply([&](auto... field) { (f(index++, field), ...); }, settingsFields);
}

constexpr auto identityFields = std::tuple{
    &Identity::name,     &Identity::nick,        &Identity::username, &Identity::realname,
    &Identity::password, &Identity::certificate, &Identity::key, &Identity::passwordRef,
    &Identity::backupNicks};
constexpr auto serverFields = std::tuple{&ServerConfig::name,
                                         &ServerConfig::host,
                                         &ServerConfig::alias,
                                         &ServerConfig::avatar,
                                         &ServerConfig::port,
                                         &ServerConfig::tls,
                                         &ServerConfig::identity,
                                         &ServerConfig::sasl,
                                         &ServerConfig::password,
                                         &ServerConfig::passwordRef,
                                         &ServerConfig::bouncer,
                                         &ServerConfig::channels,
                                         &ServerConfig::sojuAccount,
                                         &ServerConfig::sojuEnabled,
                                         &ServerConfig::sojuParent,
                                         &ServerConfig::sojuNetworkId,
                                         &ServerConfig::sojuTrustedFileHost,
                                         &ServerConfig::profile,
                                         &ServerConfig::profileConsent,
                                         &ServerConfig::trustedCertificate,
                                         &ServerConfig::proxy};

bool same(const auto &a, const auto &b) { return a == b; }
template <class T> bool same(const vector<T> &, const vector<T> &);
template <class T> bool same(const std::optional<T> &, const std::optional<T> &);
bool same(const UploadConfig &, const UploadConfig &);
bool same(const map<string, Cue> &, const map<string, Cue> &);

bool same(const TlsCertificate &a, const TlsCertificate &b) {
    return std::tie(a.host, a.port, a.sha256) == std::tie(b.host, b.port, b.sha256);
}
bool same(const auto &a, const auto &b, const auto &fields) {
    return std::apply([&](auto... field) { return (same(a.*field, b.*field) && ...); }, fields);
}
bool same(const Identity &a, const Identity &b) { return same(a, b, identityFields); }
bool same(const ServerConfig &a, const ServerConfig &b) { return same(a, b, serverFields); }
bool same(const ConnectionSetup &a, const ConnectionSetup &b) {
    return same(a.server, b.server) && same(a.identity, b.identity);
}
bool same(const Nick &a, const Nick &b) {
    return std::tie(a.name, a.account, a.prefix, a.away, a.arrived) ==
           std::tie(b.name, b.account, b.prefix, b.away, b.arrived);
}
bool same(const HistoryGap &a, const HistoryGap &b) {
    return std::tie(a.id, a.older, a.newer, a.unavailable) ==
           std::tie(b.id, b.older, b.newer, b.unavailable);
}
bool same(const HistoryState &a, const HistoryState &b) {
    return a.oldest == b.oldest && a.newest == b.newest && a.beginning == b.beginning &&
           same(a.gaps, b.gaps);
}
bool same(const UploadConfig &a, const UploadConfig &b) {
    return std::tie(a.provider, a.customEndpoint, a.expiryHours, a.litterboxExpiry, a.secret,
                    a.maxBytes, a.username, a.password, a.passwordRef) ==
           std::tie(b.provider, b.customEndpoint, b.expiryHours, b.litterboxExpiry, b.secret,
                    b.maxBytes, b.username, b.password, b.passwordRef);
}
bool same(const map<string, Cue> &a, const map<string, Cue> &b) {
    return std::ranges::equal(a, b, [](const auto &lhs, const auto &rhs) {
        const auto &[key, x] = lhs;
        const auto &[otherKey, y] = rhs;
        return key == otherKey && std::tie(x.enabled, x.volume, x.pitch, x.sound) ==
                                      std::tie(y.enabled, y.volume, y.pitch, y.sound);
    });
}
template <class T> bool same(const vector<T> &a, const vector<T> &b) {
    return std::ranges::equal(a, b, [](const T &x, const T &y) { return same(x, y); });
}
template <class T> bool same(const std::optional<T> &a, const std::optional<T> &b) {
    return a.has_value() == b.has_value() && (!a || same(*a, *b));
}
bool same(const Settings &a, const Settings &b) {
    return a.sidebar == b.sidebar && a.recentInsertText == b.recentInsertText &&
           same(a, b, settingsFields) &&
           std::tie(a.workspace, a.messageLayouts, a.channelPresence, a.bufferFools) ==
               std::tie(b.workspace, b.messageLayouts, b.channelPresence, b.bufferFools);
}

template <class T>
void collectMap(const map<string, T> &next, map<string, T> &observed,
                map<string, uint64_t> &revisions, DesktopMapEdits<T> &edits, uint64_t revision) {
    for (auto it = observed.begin(); it != observed.end();) {
        if (next.contains(it->first)) {
            ++it;
            continue;
        }
        revisions[it->first] = revision;
        edits.emplace(it->first, std::nullopt);
        it = observed.erase(it);
    }
    for (const auto &[key, value] : next) {
        auto [it, inserted] = observed.try_emplace(key, value);
        if (!inserted && it->second == value)
            continue;
        it->second = value;
        revisions[key] = revision;
        edits.emplace(key, value);
    }
}

template <class T>
void receiveMap(map<string, T> &local, map<string, T> &observed, const map<string, T> &core,
                map<string, uint64_t> &revisions, uint64_t ack, bool changed) {
    const bool acknowledged =
        std::erase_if(revisions, [&](const auto &e) { return e.second <= ack; }) != 0;
    if (!changed && !acknowledged)
        return;
    auto untouched = [&](const string &key) {
        if (revisions.contains(key))
            return false;
        const auto value = local.find(key), prior = observed.find(key);
        return value == local.end() ? prior == observed.end()
                                    : prior != observed.end() && value->second == prior->second;
    };
    for (auto it = observed.begin(); it != observed.end();) {
        if (core.contains(it->first) || !untouched(it->first)) {
            ++it;
            continue;
        }
        local.erase(it->first);
        it = observed.erase(it);
    }
    for (const auto &[key, value] : core)
        if (untouched(key)) {
            const auto prior = observed.find(key);
            if (prior == observed.end() || prior->second != value) {
                local.insert_or_assign(key, value);
                observed.insert_or_assign(key, value);
            }
        }
}

template <class T> void applyMap(map<string, T> &dest, DesktopMapEdits<T> &edits) {
    for (auto &[key, value] : edits)
        if (value)
            dest.insert_or_assign(key, std::move(*value));
        else
            dest.erase(key);
}

template <class T>
void applyProfiles(vector<T> &dest, DesktopChange<vector<T>> &change, const auto &fields) {
    if (same(dest, change.before)) {
        dest = std::move(change.after);
        return;
    }
    auto find = [](auto &profiles, const string &name) {
        return std::ranges::find(profiles, name, &T::name);
    };
    for (const auto &profile : change.before)
        if (find(change.after, profile.name) == change.after.end())
            if (const auto removed = find(dest, profile.name); removed != dest.end())
                dest.erase(removed);
    auto previous = dest.end();
    for (auto &profile : change.after) {
        const auto old = find(change.before, profile.name);
        auto current = find(dest, profile.name);
        if (old == change.before.end()) {
            if (current == dest.end())
                current = dest.insert(previous == dest.end() ? dest.end() : std::next(previous),
                                      std::move(profile));
        } else if (current != dest.end()) {
            std::apply(
                [&](auto... field) {
                    auto merge = [&](auto member) {
                        if (!same((*old).*member, profile.*member))
                            (*current).*member = std::move(profile.*member);
                    };
                    (merge(field), ...);
                },
                fields);
        }
        previous = current;
    }
}

string combineDraft(const string &source, const string &destination) {
    if (source.empty() || source == destination)
        return destination;
    return destination.empty() ? source : source + '\n' + destination;
}

void applyDraft(string &value, DesktopDraftEdit &edit) {
    auto &[before, after] = edit.text;
    if (value == before) {
        value = std::move(after);
    } else if (edit.sourceOfMerge &&
               (before.empty() || (value.starts_with(before) && value[before.size()] == '\n'))) {
        if (before.empty())
            value = combineDraft(after, value);
        else
            value.replace(0, before.size() + (after.empty() ? 1 : 0), after);
    } else if (before.empty()) {
        if (!after.empty()) {
            value += '\n';
            value += after;
        }
    } else if (value.ends_with(before) && value[value.size() - before.size() - 1] == '\n') {
        value.replace(value.size() - before.size() - (after.empty() ? 1 : 0),
                      before.size() + (after.empty() ? 1 : 0), after);
    } else {
        value = combineDraft(value, after);
    }
}

bool workspaceBufferKey(const string &key) {
    return key == "visible_buffers" || key.starts_with("last_buffer:") ||
           (!key.empty() && std::ranges::all_of(key, [](char c) { return c >= '0' && c <= '9'; }));
}

void remapKey(auto &values, const string &oldId, const string &newId) {
    if (auto node = values.extract(oldId); node) {
        values.erase(newId);
        node.key() = newId;
        values.insert(std::move(node));
    }
}

void remapActions(vector<Action> &actions, const string &oldId, const string &newId) {
    for (auto &action : actions) {
        if (action.buffer == oldId)
            action.buffer = newId;
        if (action.type == "sidebar-move-chat" && action.text == oldId)
            action.text = newId;
    }
}

void remapInput(DesktopInput &input, const string &oldId, const string &newId, bool merged) {
    if (input.activeBuffer == oldId)
        input.activeBuffer = newId;
    remapActions(input.actions, oldId, newId);
    for (auto &edit : input.drafts)
        if (edit.buffer == oldId) {
            edit.buffer = newId;
            edit.sourceOfMerge |= merged;
        }
    for (auto &[key, value] : input.settings.workspace)
        if (value == oldId && workspaceBufferKey(key))
            value = newId;
    remapKey(input.settings.messageLayouts, oldId, newId);
    remapKey(input.settings.channelPresence, oldId, newId);
    remapKey(input.settings.bufferFools, oldId, newId);
}

auto bufferFields(auto &b) {
    return std::tie(b.id, b.server, b.target, b.title, b.kind, b.topic, b.readMarker, b.avatar,
                    b.avatarPath, b.peerPresence, b.profileName, b.searchSource,
                    b.lastChatTimestamp, b.lastChatSequence,
                    b.lastChatTime, b.messagesRevision, b.messagesContentRevision,
                    b.participationRevision, b.nicks, b.typing, b.unread, b.initialHistorySync,
                    b.historyState, b.loading, b.joined, b.muted, b.archived,
                    b.notificationOverride, b.readKey);
}

template <class A, class B, size_t... I>
bool sameFields(const A &a, const B &b, std::index_sequence<I...>) {
    return (same(std::get<I>(a), std::get<I>(b)) && ...);
}

void applyBufferPatch(Buffer &b, DesktopBufferPatch &patch) {
    if (patch.metadata)
        std::apply(
            [&](auto &...field) { bufferFields(b) = std::forward_as_tuple(std::move(field)...); },
            bufferFields(*patch.metadata));
    if (!patch.messages)
        return;
    const size_t start = patch.append ? b.messages.size() : 0;
    if (patch.append) {
        b.messages.insert(b.messages.end(), std::make_move_iterator(patch.messages->begin()),
                          std::make_move_iterator(patch.messages->end()));
    } else {
        b.messages = std::move(*patch.messages);
        b.sourceMessageIndex = std::move(patch.sourceIndex);
    }
    if (patch.append && (b.kind == "channel" || b.kind == "query"))
        for (size_t i = start; i < b.messages.size(); ++i)
            b.sourceMessageIndex.try_emplace(b.messages[i].id, i);
}
} // namespace

bool DesktopSettingsEdit::empty() const {
    return fields.none() && workspace.empty() && messageLayouts.empty() &&
           channelPresence.empty() && bufferFools.empty();
}

void DesktopSettingsEdit::apply(Settings &settings) {
    if (values)
        forSettings([&](size_t i, auto member) {
            if (fields.test(i))
                settings.*member = std::move((*values).*member);
        });
    applyMap(settings.workspace, workspace);
    applyMap(settings.messageLayouts, messageLayouts);
    applyMap(settings.channelPresence, channelPresence);
    applyMap(settings.bufferFools, bufferFools);
}

bool DesktopInput::empty() const {
    return !renamesChanged && actions.empty() && settings.empty() && !identities && !servers &&
           !activeBuffer && !status && !onboardingNetwork && !firstRun && !connectionSetup &&
           !settingsSaveRequest && !dismissWhois && !dismissChannelTools &&
           !dismissChannelDirectory && drafts.empty();
}

void DesktopInput::apply(Model &model) {
    settings.apply(model.settings);
    if (identities)
        applyProfiles(model.identities, *identities, identityFields);
    if (servers)
        applyProfiles(model.servers, *servers, serverFields);
    if (activeBuffer)
        model.activeBuffer = std::move(*activeBuffer);
    if (status)
        model.status = std::move(*status);
    if (onboardingNetwork)
        model.onboardingNetwork = std::move(*onboardingNetwork);
    if (firstRun)
        model.firstRun = *firstRun;
    if (connectionSetup)
        model.connectionSetup = std::move(*connectionSetup);
    if (settingsSaveRequest)
        model.settingsSaveRequest = *settingsSaveRequest;
    auto &whois = model.whoisProfile;
    if (dismissWhois == whois.requestId && (whois.open || whois.loading)) {
        whois.open = whois.loading = false;
        ++whois.revision;
    }
    if (dismissChannelTools == model.channelTools.modesRequest)
        model.channelTools.open = false;
    if (dismissChannelDirectory == model.channelDirectory.request)
        model.channelDirectory.open = false;
    for (auto &edit : drafts)
        if (auto b = model.buffers.find(edit.buffer); b != model.buffers.end())
            applyDraft(b->second.draft, edit);
    if (model.actions.empty())
        model.actions = std::move(actions);
    else
        model.actions.insert(model.actions.end(), std::make_move_iterator(actions.begin()),
                             std::make_move_iterator(actions.end()));
}

template <class T> bool DesktopField<T>::collect(const T &value, uint64_t nextRevision) {
    if (same(observed, value))
        return false;
    observed = value;
    revision = nextRevision;
    return true;
}

template <class T> void DesktopField<T>::receive(T &dest, T value, uint64_t acknowledged) {
    if (revision > acknowledged || !same(dest, observed))
        return;
    revision = 0;
    if (!same(dest, value))
        dest = std::move(value);
    if (!same(observed, dest))
        observed = dest;
}

DesktopInput DesktopFrontend::collect(Model &model) {
    DesktopInput input;
    const uint64_t next = revision_ + 1;
    input.renamesSeen = renamesSeen_;
    input.renamesChanged = renamesSent_ != renamesSeen_;
    input.actions.swap(model.actions);
    for (auto &action : input.actions) {
        if ((action.type != "send" && action.type != "command") || action.text.empty())
            continue;
        std::unique_ptr<char, decltype(&g_free)> token(g_uuid_string_random(), g_free);
        auto &id = action.attributes["local-submission"];
        id = string(outboxLabelPrefix) + token.get();
        if (action.type != "send")
            continue;
        const auto room = model.buffers.find(action.buffer);
        if (room == model.buffers.end() ||
            (room->second.kind != "channel" && room->second.kind != "query"))
            continue;
        auto &b = room->second;
        Message row;
        row.label = row.id = id;
        row.text = action.text;
        row.reply = action.extra;
        if (const auto network = model.networks.find(b.server); network != model.networks.end())
            row.nick = network->second.nick;
        row.own = row.pending = true;
        row.sendStatus = SendStatus::Waiting;
        row.timestamp = std::time(nullptr);
        row.arrival = model.now;
        row.handoff = action.handoff;
        b.messages.push_back(std::move(row));
        optimisticSends_[b.id].push_back(next);
    }
    forSettings([&](size_t i, auto member) {
        const auto &value = model.settings.*member;
        auto &observed = observedSettings_.*member;
        if (same(observed, value))
            return;
        if (!input.settings.values)
            input.settings.values.emplace();
        (*input.settings.values).*member = observed = value;
        input.settings.fields.set(i);
        settingsRevisions_[i] = next;
    });
    collectMap(model.settings.workspace, observedSettings_.workspace, workspaceRevisions_,
               input.settings.workspace, next);
    collectMap(model.settings.messageLayouts, observedSettings_.messageLayouts, layoutRevisions_,
               input.settings.messageLayouts, next);
    collectMap(model.settings.channelPresence, observedSettings_.channelPresence,
               presenceRevisions_, input.settings.channelPresence, next);
    collectMap(model.settings.bufferFools, observedSettings_.bufferFools, foolRevisions_,
               input.settings.bufferFools, next);
    auto profiles = [&]<class T>(DesktopField<vector<T>> &field, const vector<T> &value,
                                 std::optional<DesktopChange<vector<T>>> &edit) {
        if (!same(field.observed, value)) {
            edit.emplace(std::move(field.observed), value);
            field.observed = value;
            field.revision = next;
        }
    };
    profiles(identities_, model.identities, input.identities);
    profiles(servers_, model.servers, input.servers);
    auto collect = [&](auto &field, const auto &value, auto &edit) {
        if (field.collect(value, next))
            edit.emplace(value);
    };
    collect(activeBuffer_, model.activeBuffer, input.activeBuffer);
    collect(status_, model.status, input.status);
    collect(onboardingNetwork_, model.onboardingNetwork, input.onboardingNetwork);
    collect(firstRun_, model.firstRun, input.firstRun);
    collect(connectionSetup_, model.connectionSetup, input.connectionSetup);
    collect(settingsSaveRequest_, model.settingsSaveRequest, input.settingsSaveRequest);
    if (whoisOpen_.collect(model.whoisProfile.open, next) && !model.whoisProfile.open)
        input.dismissWhois = model.whoisProfile.requestId;
    if (channelToolsOpen_.collect(model.channelTools.open, next) && !model.channelTools.open)
        input.dismissChannelTools = model.channelTools.modesRequest;
    if (channelDirectoryOpen_.collect(model.channelDirectory.open, next) &&
        !model.channelDirectory.open)
        input.dismissChannelDirectory = model.channelDirectory.request;
    for (const auto &[id, b] : model.buffers) {
        auto &local = drafts_[id].local;
        if (local.observed == b.draft)
            continue;
        input.drafts.push_back({id, {std::move(local.observed), b.draft}});
        local.observed = b.draft;
        local.revision = next;
    }
    if (!input.empty()) {
        input.revision = ++revision_;
        renamesSent_ = renamesSeen_;
    }
    return input;
}

void DesktopFrontend::apply(Model &model, DesktopUpdate &&update) {
    const auto ack = update.acknowledged;
    struct OptimisticTail {
        string buffer;
        uint64_t revision;
        Message row;
    };
    vector<OptimisticTail> local;
    for (const auto &[id, revisions] : optimisticSends_) {
        auto &messages = model.buffers.at(id).messages;
        const size_t base = messages.size() - revisions.size();
        for (size_t i = 0; i < revisions.size(); ++i)
            if (revisions[i] > ack)
                local.push_back({id, revisions[i], std::move(messages[base + i])});
        messages.resize(base);
    }
    optimisticSends_.clear();
    for (auto &rename : update.renames) {
        auto &patch = rename.replacement;
        const auto &oldId = rename.oldId;
        const auto &newId = patch.id;
        if (model.bufferWillRename)
            model.bufferWillRename(oldId, newId);
        if (oldId != newId) {
            remapActions(model.actions, oldId, newId);
            for (auto &pending : local)
                if (pending.buffer == oldId)
                    pending.buffer = newId;
            const auto old = model.buffers.find(oldId);
            const auto dest = model.buffers.find(newId);
            const auto sourceDraft = drafts_.find(oldId);
            const auto targetDraft = drafts_.find(newId);
            const uint64_t draftsRevision =
                std::max(sourceDraft == drafts_.end() ? 0 : sourceDraft->second.local.revision,
                         targetDraft == drafts_.end() ? 0 : targetDraft->second.local.revision);
            string merged =
                draftsRevision > rename.acknowledged
                    ? combineDraft(old == model.buffers.end() ? string{} : old->second.draft,
                                   dest == model.buffers.end() ? string{} : dest->second.draft)
                    : *patch.draft;
            if (old != model.buffers.end() && dest == model.buffers.end())
                remapKey(model.buffers, oldId, newId);
            else
                model.buffers.erase(oldId);
            auto &b = model.buffers[newId];
            b.id = newId;
            b.draft = merged;
            drafts_.erase(oldId);
            drafts_.insert_or_assign(
                newId, Draft{{std::move(merged), draftsRevision}, std::move(*patch.draft)});
            if (model.activeBuffer == oldId) {
                model.activeBuffer = newId;
                if (activeBuffer_.observed == oldId)
                    activeBuffer_.observed = newId;
            }
            for (auto &[key, value] : model.settings.workspace)
                if (value == oldId && workspaceBufferKey(key)) {
                    value = newId;
                    if (auto previous = observedSettings_.workspace.find(key);
                        previous != observedSettings_.workspace.end() && previous->second == oldId)
                        previous->second = newId;
                }
            auto remapSetting = [&](auto &values, auto &observed, auto &revisions) {
                if (revisions.contains(oldId) && !values.contains(oldId)) {
                    values.erase(newId);
                    observed.erase(newId);
                }
                remapKey(values, oldId, newId);
                remapKey(observed, oldId, newId);
                remapKey(revisions, oldId, newId);
            };
            remapSetting(model.settings.messageLayouts, observedSettings_.messageLayouts,
                         layoutRevisions_);
            remapSetting(model.settings.channelPresence, observedSettings_.channelPresence,
                         presenceRevisions_);
            remapSetting(model.settings.bufferFools, observedSettings_.bufferFools, foolRevisions_);
        }
        if (patch.metadata || patch.messages)
            applyBufferPatch(model.buffers[newId], patch);
        if (oldId == newId && patch.draft) {
            auto &draft = drafts_[newId];
            draft.core = std::move(*patch.draft);
            if (draft.local.revision <= rename.acknowledged) {
                model.buffers.at(newId).draft = draft.core;
                draft.local.observed = draft.core;
            }
        }
        if (model.bufferRenamed)
            model.bufferRenamed(oldId, newId);
        renamesSeen_ = rename.sequence;
    }
    for (const auto &id : update.removedBuffers) {
        model.buffers.erase(id);
        drafts_.erase(id);
    }
    for (auto &patch : update.buffers) {
        applyBufferPatch(model.buffers[patch.id], patch);
        if (patch.draft)
            drafts_[patch.id].core = std::move(*patch.draft);
    }
    for (auto &pending : local)
        if (auto b = model.buffers.find(pending.buffer); b != model.buffers.end()) {
            b->second.messages.push_back(std::move(pending.row));
            optimisticSends_[pending.buffer].push_back(pending.revision);
        }
    for (auto &[id, draft] : drafts_)
        if (auto b = model.buffers.find(id);
            b != model.buffers.end() && draft.local.revision <= ack) {
            draft.local.revision = 0;
            if (b->second.draft != draft.core)
                b->second.draft = draft.core;
            if (draft.local.observed != draft.core)
                draft.local.observed = draft.core;
        }
    for (const auto &id : update.removedMentionSources)
        model.mentionSources.erase(id);
    for (auto &patch : update.mentionSources)
        applyBufferPatch(model.mentionSources[patch.id], patch);

    const bool settingsChanged = sharedSettings_ != update.settings;
    if (settingsChanged || !update.buffers.empty() || !update.removedBuffers.empty() ||
        !update.renames.empty() || !update.mentionSources.empty() ||
        !update.removedMentionSources.empty())
        model.desktopActivityChanged = true;
    sharedSettings_ = std::move(update.settings);
    const auto &coreSettings = *sharedSettings_;
    if (settingsChanged) {
        if (model.settings.sidebar != coreSettings.sidebar)
            model.settings.sidebar = coreSettings.sidebar;
        if (model.settings.recentInsertText != coreSettings.recentInsertText)
            model.settings.recentInsertText = coreSettings.recentInsertText;
    }
    forSettings([&](size_t i, auto member) {
        auto &revision = settingsRevisions_[i];
        if (revision > ack || (!settingsChanged && revision == 0))
            return;
        revision = 0;
        if (!same(model.settings.*member, coreSettings.*member))
            model.settings.*member = coreSettings.*member;
        if (!same(observedSettings_.*member, coreSettings.*member))
            observedSettings_.*member = coreSettings.*member;
    });
    receiveMap(model.settings.workspace, observedSettings_.workspace, coreSettings.workspace,
               workspaceRevisions_, ack, settingsChanged);
    receiveMap(model.settings.messageLayouts, observedSettings_.messageLayouts,
               coreSettings.messageLayouts, layoutRevisions_, ack, settingsChanged);
    receiveMap(model.settings.channelPresence, observedSettings_.channelPresence,
               coreSettings.channelPresence, presenceRevisions_, ack, settingsChanged);
    receiveMap(model.settings.bufferFools, observedSettings_.bufferFools, coreSettings.bufferFools,
               foolRevisions_, ack, settingsChanged);
    identities_.receive(model.identities, std::move(update.identities), ack);
    servers_.receive(model.servers, std::move(update.servers), ack);
    activeBuffer_.receive(model.activeBuffer, std::move(update.activeBuffer), ack);
    status_.receive(model.status, std::move(update.status), ack);
    model.credentialMigrationError = std::move(update.credentialMigrationError);
    onboardingNetwork_.receive(model.onboardingNetwork, std::move(update.onboardingNetwork), ack);
    firstRun_.receive(model.firstRun, update.firstRun, ack);
    connectionSetup_.receive(model.connectionSetup, std::move(update.connectionSetup), ack);
    model.networks = std::move(update.networks);
    model.quit |= update.quit;
    model.draftResetRevision = update.draftResetRevision;
    model.preferencesResetRevision = update.preferencesResetRevision;
    model.cacheResetRevision = update.cacheResetRevision;
    model.chatSummaryResetRevision = update.chatSummaryResetRevision;
    model.settingsSaveResult = std::move(update.settingsSaveResult);
    if (model.readAllResult.requestId != update.readAllResult.requestId) {
        model.readAllResult = update.readAllResult;
        model.desktopActivityChanged = true;
    }
    if (update.chatSummaryHistory)
        model.chatSummaryHistory = std::move(update.chatSummaryHistory);
    if (whoisOpen_.revision > ack) {
        update.whoisProfile.open = model.whoisProfile.open;
        update.whoisProfile.loading = model.whoisProfile.loading;
        update.whoisProfile.revision = model.whoisProfile.revision;
        update.whoisProfile.requestId = model.whoisProfile.requestId;
    } else {
        whoisOpen_.revision = 0;
        whoisOpen_.observed = update.whoisProfile.open;
    }
    if (auto &tools = update.channelTools) {
        if (channelToolsOpen_.revision > ack &&
            tools->modesRequest == model.channelTools.modesRequest) {
            tools->open = model.channelTools.open;
        } else {
            channelToolsOpen_.revision = 0;
            channelToolsOpen_.observed = tools->open;
        }
        model.channelTools = std::move(*tools);
    }
    model.whoisProfile = std::move(update.whoisProfile);
    if (channelDirectoryOpen_.revision > ack &&
        model.channelDirectory.request == update.channelDirectory.request) {
        update.channelDirectory.open = model.channelDirectory.open;
    } else {
        channelDirectoryOpen_.revision = 0;
        channelDirectoryOpen_.observed = update.channelDirectory.open;
    }
    model.channelDirectory = std::move(update.channelDirectory);
    if (update.dcc)
        model.dcc = *update.dcc;
    model.pendingSourceJump = std::move(update.pendingSourceJump);
    if (model.effects.empty())
        model.effects = std::move(update.effects);
    else
        model.effects.insert(model.effects.end(), std::make_move_iterator(update.effects.begin()),
                             std::make_move_iterator(update.effects.end()));
}

void DesktopProjection::bind(Model &model) {
    model.bufferWillRename = [this, &model](const string &oldId, const string &newId) {
        renameMerges_ = oldId != newId && model.buffers.contains(newId);
    };
    model.bufferRenamed = [this, &model](const string &oldId, const string &newId) {
        const auto &buffer = model.buffers.at(newId);
        const bool changedId = oldId != newId;
        const bool collision = changedId && buffers_.contains(newId);
        if (changedId) {
            if (collision)
                buffers_.erase(oldId);
            else
                remapKey(buffers_, oldId, newId);
        }
        auto patch =
            projectBuffer(newId, buffer, buffers_, collision).value_or(DesktopBufferPatch{});
        patch.id = newId;
        const auto sequence = ++renameSequence_;
        if (changedId) {
            if (!patch.draft)
                patch.draft = buffer.draft;
            renameRoutes_.push_back({sequence, oldId, newId, renameMerges_});
        }
        renames_.push_back({sequence, appliedRevision_, oldId, std::move(patch)});
    };
}

void DesktopProjection::apply(Model &model, DesktopInput &&input) {
    while (!renameRoutes_.empty() && renameRoutes_.front().sequence <= input.renamesSeen)
        renameRoutes_.pop_front();
    for (const auto &route : renameRoutes_)
        remapInput(input, route.oldId, route.newId, route.merged);
    appliedRevision_ = input.revision;
    input.apply(model);
}

std::optional<DesktopBufferPatch>
DesktopProjection::projectBuffer(const string &id, const Buffer &b,
                                 map<string, BufferBaseline> &baseline, bool invalidate) {
    auto [entry, fresh] = baseline.try_emplace(id);
    auto &last = entry->second;
    const auto fields = bufferFields(b);
    const bool metadataChanged =
        fresh || invalidate ||
        !sameFields(fields, bufferFields(last.metadata),
                    std::make_index_sequence<std::tuple_size_v<decltype(fields)>>{});
    const auto *front = b.messages.empty() ? nullptr : &b.messages.front();
    const bool append =
        !fresh && !invalidate && last.size <= b.messages.size() &&
        last.metadata.messagesRevision == b.messagesRevision &&
        last.metadata.messagesContentRevision == b.messagesContentRevision &&
        (last.size == 0 ||
         (last.frontId == front->id && last.frontLabel == front->label &&
          last.frontSequence == front->storageSequence && last.frontArrival == front->arrival));
    const bool messagesChanged = !append || last.size != b.messages.size();
    const bool draftChanged = fresh || invalidate || last.draft != b.draft;
    if (!metadataChanged && !messagesChanged && !draftChanged)
        return std::nullopt;
    DesktopBufferPatch patch;
    patch.id = id;
    if (metadataChanged) {
        bufferFields(last.metadata) = fields;
        patch.metadata = last.metadata;
    }
    if (draftChanged)
        patch.draft = last.draft = b.draft;
    if (messagesChanged) {
        patch.messages.emplace(b.messages.begin() + (append ? last.size : 0), b.messages.end());
        patch.append = append;
        if (!append && (b.kind == "channel" || b.kind == "query"))
            for (size_t i = 0; i < b.messages.size(); ++i)
                patch.sourceIndex.try_emplace(b.messages[i].id, i);
        last.size = b.messages.size();
        if (front) {
            last.frontId = front->id;
            last.frontLabel = front->label;
            last.frontSequence = front->storageSequence;
            last.frontArrival = front->arrival;
        }
    }
    return patch;
}

void DesktopProjection::projectBuffers(const map<string, Buffer> &source,
                                       map<string, BufferBaseline> &baseline,
                                       vector<DesktopBufferPatch> &patches,
                                       vector<string> &removed) {
    for (auto it = baseline.begin(); it != baseline.end();) {
        if (source.contains(it->first)) {
            ++it;
            continue;
        }
        removed.push_back(it->first);
        it = baseline.erase(it);
    }
    for (const auto &[id, b] : source)
        if (auto patch = projectBuffer(id, b, baseline))
            patches.push_back(std::move(*patch));
}

DesktopUpdate DesktopProjection::publish(Model &model, uint64_t acknowledged) {
    DesktopUpdate update;
    update.acknowledged = acknowledged;
    if (!settings_ || !same(*settings_, model.settings))
        settings_ = std::make_shared<const Settings>(model.settings);
    update.settings = settings_;
    update.identities = model.identities;
    update.servers = model.servers;
    update.networks = model.networks;
    update.activeBuffer = model.activeBuffer;
    update.status = model.status;
    update.credentialMigrationError = model.credentialMigrationError;
    update.onboardingNetwork = model.onboardingNetwork;
    update.firstRun = model.firstRun;
    update.quit = model.quit;
    update.connectionSetup = model.connectionSetup;
    update.draftResetRevision = model.draftResetRevision;
    update.preferencesResetRevision = model.preferencesResetRevision;
    update.cacheResetRevision = model.cacheResetRevision;
    update.chatSummaryResetRevision = model.chatSummaryResetRevision;
    update.settingsSaveResult = model.settingsSaveResult;
    update.readAllResult = model.readAllResult;
    update.chatSummaryHistory = std::exchange(model.chatSummaryHistory, std::nullopt);
    update.whoisProfile = model.whoisProfile;
    const auto &tools = model.channelTools;
    const std::array toolsStamp{tools.revision, tools.sessionGeneration, uint64_t(tools.open)};
    if (channelToolsStamp_ != toolsStamp) {
        channelToolsStamp_ = toolsStamp;
        update.channelTools = tools;
    }
    update.channelDirectory = model.channelDirectory;
    if (!dcc_ || *dcc_ != model.dcc) {
        dcc_ = std::make_shared<const DccPanel>(model.dcc);
        update.dcc = dcc_;
    }
    update.pendingSourceJump = model.pendingSourceJump;
    update.effects.swap(model.effects);
    update.renames.swap(renames_);
    projectBuffers(model.buffers, buffers_, update.buffers, update.removedBuffers);
    if (mentionSourcesRevision_ != model.mentionSourcesRevision) {
        mentionSourcesRevision_ = model.mentionSourcesRevision;
        projectBuffers(model.mentionSources, mentionSources_, update.mentionSources,
                       update.removedMentionSources);
    }
    return update;
}
} // namespace blast
