#include "../src/application.hpp"
#include "../src/desktop_model.hpp"
#include "../src/theme/theme.hpp"
#include "../src/ui/transcript.hpp"
#include "../src/ui/ui.hpp"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <core/application_identity.h>
#include <core/input/key_modifiers.h>
#include <core/text_clipboard.h>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <render/scene/input_dispatcher.h>
#include <set>
#include <spawn.h>
#include <sys/wait.h>
#include <ui/controls/input.h>
#include <unistd.h>
#include <vector>

extern char **environ;

namespace {
class Clipboard final : public TextClipboard {
  public:
    TextCallback pending;
    std::optional<std::string> clipboardText() override { return std::nullopt; }
    void setClipboardText(std::string) override {}
    void requestClipboardText(TextCallback callback) override { pending = std::move(callback); }
};
Input *inputWithText(Node &node, const std::string &text, const Input *skip = nullptr) {
    if (auto *input = dynamic_cast<Input *>(&node);
        input && input != skip && input->value() == text)
        return input;
    for (const auto &child : node.children())
        if (auto *input = inputWithText(*child, text, skip))
            return input;
    return nullptr;
}
void compose(Input &input, const std::string &text) {
    static_cast<TextInputClient &>(input).textInputApplyEdit(
        {.commitText = {},
         .preeditText = text,
         .preeditCursorBegin = int(text.size()),
         .preeditCursorEnd = int(text.size()),
         .hasPreedit = true});
}
void cancelComposition(Input &input) {
    static_cast<TextInputClient &>(input).textInputResetPreedit();
}
void isolatedLinkFocusCheck(const std::filesystem::path &root) {
    auto executable = std::filesystem::canonical("/proc/self/exe").string();
    char mode[] = "link-focus";
    char *arguments[] = {executable.data(), mode, nullptr};
    std::string childPath = "PATH=" + root.string() + "/missing-native-url-opener";
    std::size_t count = 0;
    while (environ[count])
        ++count;
    std::vector<char *> environment;
    environment.reserve(count + 2);
    for (auto **entry = environ; *entry; ++entry)
        if (!std::string_view(*entry).starts_with("PATH="))
            environment.push_back(*entry);
    environment.push_back(childPath.data());
    environment.push_back(nullptr);
    pid_t child = -1;
    assert(posix_spawn(&child, executable.c_str(), nullptr, nullptr, arguments,
                       environment.data()) == 0);
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    assert(waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
void transcriptCollisions() {
    blast::Model model;
    for (const auto *id : {"source", "destination", "other"}) {
        auto &buffer = model.buffers[id];
        buffer.id = buffer.target = id;
        blast::Message message;
        message.id = id;
        message.text = id;
        message.nick = "person";
        buffer.messages.push_back(message);
        ++buffer.messagesRevision;
    }
    Clipboard clipboard;
    blast::PaneState destinationPane{.id = 1, .buffer = "source", .reply = {}};
    blast::PaneState sourcePane{.id = 2, .buffer = "destination", .reply = {}};
    blast::PaneState inactivePane{.id = 3, .buffer = "source", .reply = {}};
    blast::TranscriptView destination(model, destinationPane, clipboard, [](auto) {}, [](auto) {});
    blast::TranscriptView source(model, sourcePane, clipboard, [](auto) {}, [](auto) {});
    blast::TranscriptView inactive(model, inactivePane, clipboard, [](auto) {}, [](auto) {});
    destination.sync();
    destinationPane.following = false;
    destinationPane.unseen = 7;
    destinationPane.buffer = "destination";
    destination.sync();
    destinationPane.following = false;
    destinationPane.unseen = 9;
    source.sync();
    sourcePane.buffer = "source";
    source.sync();
    sourcePane.following = false;
    sourcePane.unseen = 4;
    inactive.sync();
    inactivePane.buffer = "destination";
    inactive.sync();
    inactivePane.following = false;
    inactivePane.unseen = 8;
    inactivePane.buffer = "other";
    inactive.sync();
    auto &merged = model.buffers.at("destination");
    merged.messages.push_front(model.buffers.at("source").messages.front());
    ++merged.messagesRevision;
    model.buffers.erase("source");
    destination.remapBuffer("source", "destination");
    source.remapBuffer("source", "destination");
    inactive.remapBuffer("source", "destination");
    sourcePane.buffer = "destination";
    destination.sync();
    source.sync();
    inactive.sync();
    assert(!destinationPane.following && destinationPane.unseen == 9);
    assert(!sourcePane.following && sourcePane.unseen == 4);
    for (auto pair : {std::pair{&destination, &destinationPane}, std::pair{&source, &sourcePane}}) {
        const auto unseen = pair.second->unseen;
        pair.second->buffer = "other";
        pair.first->sync();
        pair.second->buffer = "destination";
        pair.first->sync();
        assert(!pair.second->following && pair.second->unseen == unseen);
    }
    inactivePane.buffer = "destination";
    inactive.sync();
    assert(!inactivePane.following && inactivePane.unseen == 8);
    destination.remapBuffer("destination", "destination");
    destination.sync();
    assert(destinationPane.unseen == 9);
}
} // namespace

void runModalFocusRemapChecks(
    blast::Model &,
    const std::function<void(const std::string &, const std::string &)> &renameBuffer,
    const std::function<void(const std::string &, blast::Message)> &appendMessage);
void runTranscriptLinkFocusCheck(
    blast::Model &,
    const std::function<void(const std::string &, const std::string &)> &renameBuffer,
    const std::function<void(const std::string &)> &closeBuffer);

namespace blast {
// Use the existing reducer regression friend, in a separate executable, so these
// checks cross the real core callback rather than reproducing its migration.
struct ApplicationRegression {
    static void prepare(Application &app) {
        app.model = Model{};
        app.model.firstRun = false;
        app.model.settings.retentionDays = 0;
        app.model.settings.reducedMotion = true;
        app.model.now = 100;
        app.model.networks["test"].nick = "Me";
    }
    static void unchangedDocument() {
        Application app;
        prepare(app);
        Theme theme;
        theme.update(app.model);
        auto &buffer = app.buffer("test", "Before", "query");
        buffer.draft = "alpha";
        const auto oldId = buffer.id;
        const auto otherId = app.buffer("test", "Other", "query").id;
        app.model.activeBuffer = oldId;
        Clipboard clipboard;
        InputDispatcher dispatcher;
        {
            Ui ui(app.model, clipboard);
            dispatcher.setSceneRoot(&ui.root());
            ui.setInputDispatcher(dispatcher);
            ui.update(1000, 700, 1);
            auto *input = inputWithText(ui.root(), "alpha");
            assert(input && app.model.bufferRenamed);
            dispatcher.setFocus(input->inputArea());
            assert(input->insertText("x"));
            ui.execute("undo");
            assert(input->value() == "alpha" && !input->editingState().history->redo.empty());
            compose(*input, "猫");
            const auto state = input->editingState();
            const auto undo = state.history->undo, redo = state.history->redo;
            app.renameBuffer(oldId, "After");
            const auto newId = app.model.activeBuffer;
            assert(newId != oldId && input->editingStateMatches(state));
            assert(state.history->undo == undo && state.history->redo == redo);
            assert(dispatcher.focusedArea() == input->inputArea());
            assert(app.model.activeBuffer == newId);
            assert(app.model.settings.workspace.at("visible_buffers") == newId);
            app.renameBuffer(newId, "AFTER");
            assert(input->editingStateMatches(state));
            cancelComposition(*input);
            ui.execute("paste");
            assert(clipboard.pending);
            app.renameBuffer(newId, "Final");
            const auto finalId = app.model.activeBuffer;
            auto reply = std::move(clipboard.pending);
            reply(std::string("!"));
            assert(input->value() == "alpha!" && app.model.buffers.at(finalId).draft == "alpha!");
            const auto inactive = input->editingState();
            ui.execute("buffer:" + otherId);
            app.renameBuffer(finalId, "Inactive");
            const auto inactiveId = std::string("test/inactive");
            ui.execute("buffer:" + inactiveId);
            assert(input->editingStateMatches(inactive));
            assert(app.model.buffers.at(inactiveId).draft == "alpha!");
            dispatcher.setFocus(nullptr);
            dispatcher.setSceneRoot(nullptr);
        }
        assert(!app.model.bufferRenamed);
    }
    static void collision(bool focusSource) {
        Application app;
        prepare(app);
        Theme theme;
        theme.update(app.model);
        auto &old = app.buffer("test", "Source", "query");
        old.draft = "source";
        const auto oldId = old.id;
        auto &destination = app.buffer("test", "Destination", "query");
        destination.draft = "destination";
        const auto newId = destination.id;
        app.model.activeBuffer = oldId;
        Clipboard clipboard;
        InputDispatcher dispatcher;
        Ui ui(app.model, clipboard);
        dispatcher.setSceneRoot(&ui.root());
        ui.setInputDispatcher(dispatcher);
        ui.update(1200, 800, 1);
        ui.execute("buffer:" + newId);
        ui.execute("buffer:" + oldId);
        auto *source = inputWithText(ui.root(), "source");
        auto *target = inputWithText(ui.root(), "destination");
        assert(source && target && source != target);
        assert(source->insertText("1") && target->insertText("2"));
        ui.execute("buffer:" + (focusSource ? oldId : newId));
        auto *active = focusSource ? source : target;
        dispatcher.setFocus(active->inputArea());
        compose(*source, "猫");
        compose(*target, "犬");
        const auto kept = active->editingState();
        const auto losingText = (focusSource ? target : source)->value();
        const std::string merged = "source1\ndestination2";
        app.renameBuffer(oldId, "Destination");
        assert(app.model.buffers.at(newId).draft == merged);
        const auto state = active->editingState();
        assert(state.history == kept.history && state.preeditBase);
        assert(state.preeditBase->value == merged);
        assert(state.current.value ==
               (focusSource ? "source1猫\ndestination2" : "source1\ndestination2犬"));
        const auto shift = focusSource ? 0u : std::string("source1\n").size();
        assert(state.current.cursorPos == kept.current.cursorPos + shift);
        assert(state.preeditStart == kept.preeditStart + shift);
        assert(active->editingStateMatches(state));
        assert(dispatcher.focusedArea() == active->inputArea());
        assert(app.model.activeBuffer == newId);
        assert(inputWithText(ui.root(), state.current.value) == active);
        assert(app.model.settings.workspace.at("visible_buffers") == newId);
        cancelComposition(*active);
        assert(active->value() == merged);
        dispatcher.keyEvent('z', 'z', KeyMod::Ctrl, true);
        assert(active->value() == (focusSource ? "source1" : "destination2"));
        dispatcher.keyEvent('y', 'y', KeyMod::Ctrl, true);
        assert(active->value() == merged);
        std::set<std::string> recovered;
        while (!active->editingState().history->undo.empty()) {
            ui.execute("undo");
            recovered.insert(active->value());
        }
        assert(recovered.contains("source") && recovered.contains("destination"));
        assert(recovered.contains(losingText));
        dispatcher.setFocus(nullptr);
        dispatcher.setSceneRoot(nullptr);
    }
    static void identicalDraftCollision() {
        Application app;
        prepare(app);
        Theme theme;
        theme.update(app.model);
        auto &old = app.buffer("test", "SameSource", "query");
        old.draft = "same";
        const auto oldId = old.id;
        auto &destination = app.buffer("test", "SameDestination", "query");
        destination.draft = "same";
        const auto newId = destination.id;
        app.model.activeBuffer = oldId;
        Clipboard clipboard;
        InputDispatcher dispatcher;
        Ui ui(app.model, clipboard);
        dispatcher.setSceneRoot(&ui.root());
        ui.setInputDispatcher(dispatcher);
        ui.update(1200, 800, 1);
        auto *source = inputWithText(ui.root(), "same");
        assert(source && app.model.activeBuffer == oldId);
        ui.execute("buffer:" + newId);
        auto *target = inputWithText(ui.root(), "same", source);
        assert(target && app.model.activeBuffer == newId);
        ui.execute("buffer:" + oldId);
        assert(source->insertText("1"));
        ui.execute("undo");
        ui.execute("buffer:" + newId);
        assert(target->insertText("2"));
        ui.execute("undo");
        ui.execute("buffer:" + oldId);
        const auto state = source->editingState();
        const auto redo = state.history->redo;
        app.renameBuffer(oldId, "SameDestination");
        assert(app.model.buffers.at(newId).draft == "same");
        assert(source->editingStateMatches(state));
        assert(app.model.activeBuffer == newId);
        assert(app.model.settings.workspace.at("visible_buffers") == newId);
        ui.execute("buffer:" + newId);
        assert(inputWithText(ui.root(), "same") == source);
        assert(state.history->redo == redo);
        assert(std::any_of(state.history->undo.begin(), state.history->undo.end(),
                           [](const auto &snapshot) { return snapshot.value == "same2"; }));
        dispatcher.keyEvent('y', 'y', KeyMod::Ctrl, true);
        assert(source->value() == "same1");
        dispatcher.setFocus(nullptr);
        dispatcher.setSceneRoot(nullptr);
    }
    static void modalFocusRemap() {
        Application app;
        prepare(app);
        runModalFocusRemapChecks(
            app.model,
            [&](const std::string &oldId, const std::string &target) {
                app.renameBuffer(oldId, target);
            },
            [&](const std::string &id, Message message) {
                auto *buffer = app.findBuffer(id);
                assert(buffer && app.insert(*buffer, std::move(message), false));
            });
    }
    static void chatSummaryHistory() {
        Application app;
        prepare(app);
        app.storage_.prune(app.model.settings);
        auto &source = app.buffer("test", "#history", "channel");
        const auto &other = app.buffer("test", "#other", "channel");
        app.model.activeBuffer = other.id;
        setFoolRule(app.model, {"Hidden", "test", FoolDisplay::Hidden});
        setFoolRule(app.model, {"Dimmed", "test", FoolDisplay::Dimmed});
        source.readMarker = "backlog-2003";
        source.unread = 4;
        source.draft = "unsent draft";

        constexpr int64_t base = 1'600'000'000;
        const auto message = [&](string id, string time, string nick = "Visitor") {
            Message row;
            row.id = row.text = std::move(id);
            row.nick = std::move(nick);
            row.time = std::move(time);
            row.timestamp = irc::parseTimestampParts(row.time)->seconds;
            return row;
        };
        {
            auto batch = app.storage_.historyWrite();
            const auto save = [&](const Message &row) {
                app.storage_.append(source.id, row, "", 0, false, &source);
            };
            for (int i = 0; i < 2005; ++i) {
                Message row;
                row.id = row.text = "backlog-" + std::to_string(i);
                row.nick = "Visitor";
                row.timestamp = base + i;
                save(row);
            }
            // Insertion order differs from both fractional time and playback tie order.
            auto colored = message("fraction-late", "2020-09-13T13:16:40.700Z");
            colored.text = "\00304fraction\003-late";
            save(colored);
            save(message("tie-a", "2020-09-13T13:16:40.100Z"));
            save(message("tie-b", "2020-09-13T13:16:40.100Z", "Dimmed"));
            batch.reconcileOrder(source.id, {"tie-b", "tie-a"}, false);
            auto sent = message("sent-without-echo", "2020-09-13T13:16:40.800Z", "Me");
            sent.own = true;
            sent.sendStatus = SendStatus::Sent;
            save(sent);
            auto excluded = message("live-redaction", "2020-09-13T13:16:41Z");
            save(excluded);
            excluded = message("hidden-body", "2020-09-13T13:16:41Z", "Hidden");
            save(excluded);
            excluded = message("no-nick", "2020-09-13T13:16:41Z", "");
            save(excluded);
            excluded = message("no-body", "2020-09-13T13:16:41Z");
            excluded.text.clear();
            save(excluded);
            excluded = message("presence", "2020-09-13T13:16:41Z");
            excluded.presence = true;
            save(excluded);
            excluded = message("durable-redaction", "2020-09-13T13:16:41Z");
            excluded.deleted = true;
            save(excluded);
            excluded = message("provisional", "2020-09-13T13:16:41Z", "Me");
            excluded.own = true;
            excluded.sendStatus = SendStatus::Unknown;
            save(excluded);
            app.storage_.append(other.id, message("other-buffer", "2020-09-13T13:16:42Z"),
                                "", 0, false, &other);
            batch.commit();
        }

        auto edited = app.storage_.message(source.id, "tie-a").value();
        edited.storageSequence = 0; // ID alone identifies the saved overlap.
        edited.text = "live edit";
        auto redacted = app.storage_.message(source.id, "live-redaction").value();
        redacted.id = "different-live-id"; // Sequence alone identifies the saved overlap.
        redacted.deleted = true;
        auto live = message("latest-live", "2020-09-13T13:16:40.900Z");
        live.text = "\002latest action";
        live.action = true;
        source.messages = {live, std::move(edited), std::move(redacted)};
        for (auto status : {SendStatus::Queued, SendStatus::Waiting, SendStatus::Failed,
                            SendStatus::Unknown}) {
            auto ghost = message("live-ghost-" + std::to_string(static_cast<int>(status)),
                                 "2020-09-13T13:16:43Z", "Me");
            ghost.own = true;
            ghost.sendStatus = status;
            source.messages.push_back(std::move(ghost));
        }
        const auto transcript = source.messages;
        uint64_t requestId = 0;
        const auto request = [&](const char *limit) -> const ChatSummaryHistory & {
            app.action({.type = "chat-summary-history", .buffer = source.id, .text = limit,
                        .extra = {}, .requestId = ++requestId});
            const auto &result = app.model.chatSummaryHistory.value();
            assert(result.requestId == requestId && result.error.empty());
            return result;
        };

        const auto &recent = request("6").messages;
        assert(recent.size() == 6);
        assert(recent[0].text == "backlog-2004" && recent[1].text == "tie-b" &&
               recent[2].text == "live edit" && recent[3].text == "fraction-late" &&
               recent[4].text == "sent-without-echo" && recent[5].text == "latest action" &&
               recent[5].action);

        const auto &capped = request("2500").messages;
        assert(capped.size() == 2000 && capped.front().text == "backlog-10" &&
               capped.back().text == "latest action");
        DesktopProjection projection;
        DesktopFrontend frontend;
        Model desktop;
        frontend.apply(desktop, projection.publish(app.model, 0));
        frontend.apply(desktop, projection.publish(app.model, 0));
        assert(!app.model.chatSummaryHistory && desktop.chatSummaryHistory &&
               desktop.chatSummaryHistory->messages.front().text == "backlog-10");
        assert(source.messages == transcript && source.readMarker == "backlog-2003" &&
               source.unread == 4 && source.draft == "unsent draft" && !source.loading &&
               app.model.activeBuffer == other.id);

        app.savingAllowed_ = false;
        const auto &loadedOnly = request("2000").messages;
        assert(loadedOnly.size() == 2 && loadedOnly.front().text == "live edit" &&
               loadedOnly.back().text == "latest action");
    }
    static void chatSummaryArchive() {
        const string room = "test/#archive-source";
        const string pending = "send while the archive is active";
        std::deque<Message> expected;
        {
            Application app;
            prepare(app);
            app.model.identities.emplace_back();
            auto &profile = app.model.servers.emplace_back();
            profile.name = "test";
            profile.sojuEnabled = false;
            auto &source = app.buffer("test", "#archive-source", "channel");
            app.model.activeBuffer = room;
            app.model.settings.maxMessages = 1;
            app.model.settings.retentionDays = 1;
            app.model.actions = {
                {"save-chat-summary", room, "# Notes\n\nFirst summary\n", "#archive-source / Test"},
                {"save-chat-summary", room, "- Second summary", "#archive-source / Test"},
            };
            app.dispatchActions();
            assert(app.model.activeBuffer == room);
            const auto &archive = app.model.buffers.at(ChatSummariesBufferId);
            assert(archive.title == "Chat Summaries" && archive.kind == "summary" &&
                   archive.messages.size() == 2 &&
                   archive.messages[0].text == "# Notes\n\nFirst summary\n" &&
                   archive.messages[1].text == "- Second summary");
            expected = archive.messages;
            app.model.actions = {
                {"show-chat-summaries", {}, {}, {}},
                {"read", ChatSummariesBufferId, expected.back().id, {}},
                {"read-all", {}, {}, {}},
                {"send", ChatSummariesBufferId, "not an IRC destination", {}},
                {"send", room, pending, {}},
            };
            app.dispatchActions();
            app.trim();
            assert(app.model.activeBuffer == ChatSummariesBufferId && archive.messages == expected);
            assert(archive.draft.empty() && archive.readMarker.empty() && archive.unread == 0);
            assert(source.messages.size() == 1 && source.messages.back().text == pending &&
                   source.messages.back().sendStatus == SendStatus::Waiting);
            app.action({"close_buffer", ChatSummariesBufferId, {}, {}});
            assert(!app.model.buffers.contains(ChatSummariesBufferId) &&
                   app.model.activeBuffer != ChatSummariesBufferId);
            app.action({"show-chat-summaries", {}, {}, {}});
            assert(app.model.buffers.at(ChatSummariesBufferId).messages == expected);
            app.action({"close_buffer", ChatSummariesBufferId, {}, {}});
            assert(app.save());
        }
        {
            Application reopened;
            assert(reopened.model.buffers.at(ChatSummariesBufferId).messages == expected);
            assert(reopened.model.buffers.at(room).draft == pending);
            reopened.action({"show-chat-summaries", {}, {}, {}});
            assert(reopened.model.activeBuffer == ChatSummariesBufferId);
            Action late{"save-chat-summary", room, "late result", "#archive-source / Test",
                        reopened.model.chatSummaryResetRevision};
            reopened.action({"clear-local-data", {}, "history", {}});
            reopened.action(late);
            assert(reopened.model.buffers.at(ChatSummariesBufferId).messages.empty() &&
                   reopened.model.buffers.at(room).draft == pending);
            reopened.action({"close_buffer", ChatSummariesBufferId, {}, {}});
            reopened.savingAllowed_ = false;
            late.requestId = reopened.model.chatSummaryResetRevision;
            reopened.action(late);
            assert(!reopened.model.buffers.contains(ChatSummariesBufferId) &&
                   reopened.model.status.starts_with("Could not save chat summary:"));
            reopened.savingAllowed_ = true;
            reopened.action({"show-chat-summaries", {}, {}, {}});
            assert(reopened.model.buffers.at(ChatSummariesBufferId).messages.empty());
        }
    }
    static void runDeferredCoreCb() {
        Application app;
        prepare(app);
        runTranscriptLinkFocusCheck(
            app.model,
            [&](const std::string &oldId, const std::string &target) {
                app.renameBuffer(oldId, target);
            },
            [&](const std::string &id) {
                Action close{};
                close.type = "close_buffer";
                close.buffer = id;
                app.action(close);
            });
    }
    static void run() {
        unchangedDocument();
        collision(true);
        collision(false);
        identicalDraftCollision();
        modalFocusRemap();
        transcriptCollisions();
    }
};
} // namespace blast

void runComposerCheck();
void runComposerNativeCheck(bool predictionOnly);
void runComposerPaletteNativeCheck();
void runFindAnythingCheck();
void runSettingsCheck();
void runTranscriptCheck();
void runUiIntegrationCheck();
void runChatSummaryUiCheck();
void runFurnaceUiCheck();
void runHalfpipeUiCheck();
void runBmxUiCheck();
void runDoomUiCheck();
void runSidebarCheck();
void runChannelUiChecks();
void runDccUiCheck();
void checkMediaPreview();

int main(int argc, char **argv) {
    if (argc != 2)
        return 2;
    setApplicationIdentity({.name = "blastirc", .envPrefix = "BLASTIRC"});
    blast::configureNativeControlBindings();
    char name[] = "/tmp/blastirc-native-rename-check-XXXXXX";
    const auto *created = mkdtemp(name);
    assert(created);
    const std::filesystem::path path(created);
    assert(setenv("XDG_CONFIG_HOME", created, 1) == 0);
    assert(setenv("XDG_DATA_HOME", created, 1) == 0);
    const std::string_view check(argv[1]);
    bool handled = true;
    if (check == "rename")
        blast::ApplicationRegression::run();
    else if (check == "composer")
        runComposerCheck();
    else if (check == "composer-native" || check == "composer-prediction-native")
        runComposerNativeCheck(check == "composer-prediction-native");
    else if (check == "composer-palette-native")
        runComposerPaletteNativeCheck();
    else if (check == "palette")
        runFindAnythingCheck();
    else if (check == "settings")
        runSettingsCheck();
    else if (check == "transcript")
        runTranscriptCheck();
    else if (check == "chat-summary-ui")
        runChatSummaryUiCheck();
    else if (check == "chat-summary-history") {
        blast::ApplicationRegression::chatSummaryHistory();
        blast::ApplicationRegression::chatSummaryArchive();
    } else if (check == "furnace")
        runFurnaceUiCheck();
    else if (check == "halfpipe")
        runHalfpipeUiCheck();
    else if (check == "bmx")
        runBmxUiCheck();
    else if (check == "doom")
        runDoomUiCheck();
    else if (check == "channels")
        runChannelUiChecks();
    else if (check == "dcc-ui")
        runDccUiCheck();
    else if (check == "media-preview")
        checkMediaPreview();
    else if (check == "sidebar")
        runSidebarCheck();
    else if (check == "shell") {
        runUiIntegrationCheck();
        isolatedLinkFocusCheck(path);
    } else if (check == "link-focus") {
        const auto *openerPath = std::getenv("PATH");
        const std::filesystem::path openerDirectory = openerPath ? openerPath : "";
        // Direct invocations must not be able to launch the user's desktop opener.
        if (!openerPath || std::string_view(openerPath).find(':') != std::string_view::npos ||
            !openerDirectory.is_absolute() || std::filesystem::exists(openerDirectory))
            handled = false;
        else
            blast::ApplicationRegression::runDeferredCoreCb();
    } else
        handled = false;
    std::filesystem::remove_all(path);
    return handled ? 0 : 2;
}
