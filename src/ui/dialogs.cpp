#include "dialogs.hpp"

#include "../irc/dcc.hpp"
#include "../irc/protocol.hpp"
#include "../key_bindings.hpp"
#include "../model.hpp"
#include "../platform/chat_summary.hpp"
#include "../platform/file_picker.hpp"
#include "../spellcheck.hpp"
#include "../platform/desktop_services.hpp"
#include "../storage.hpp"
#include "../theme/theme.hpp"
#include "channel_avatar.hpp"
#include "foundry_avatar.hpp"
#include "logic.hpp"
#include "summary_markdown.hpp"
#include "transcript.hpp"
#include "ui.hpp"

#include <core/input/key_modifiers.h>
#include <core/input/keybind_matcher.h>
#include <core/log.h>
#include <core/text_clipboard.h>
#include <fontconfig/fontconfig.h>
#include <gio/gio.h>
#include <glib.h>
#include <render/animation/animation_manager.h>
#include <render/scene/input_dispatcher.h>
#include <ui/controls/box.h>
#include <ui/controls/button.h>
#include <ui/controls/flex.h>
#include <ui/controls/input.h>
#include <ui/controls/label.h>
#include <ui/controls/roving_list_nav.h>
#include <ui/controls/scroll_view.h>
#include <ui/controls/select.h>
#include <ui/controls/select_popup_context.h>
#include <ui/controls/slider.h>
#include <ui/controls/spinner.h>
#include <ui/controls/toggle.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <initializer_list>
#include <iterator>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <utility>
#include <vector>

namespace blast {
namespace {
std::vector<std::string> words(std::string text) {
    std::replace(text.begin(), text.end(), ',', ' ');
    std::istringstream stream(text);
    std::vector<std::string> result;
    for (std::string word; stream >> word;)
        result.push_back(std::move(word));
    return result;
}

std::string settingsSearchKey(std::string_view text) {
    std::string key;
    key.reserve(text.size());
    bool space = false;
    for (unsigned char ch : text) {
        if (std::isspace(ch)) {
            space = !key.empty();
        } else {
            if (space)
                key += ' ';
            key += static_cast<char>(std::tolower(ch));
            space = false;
        }
    }
    return key;
}

int settingsTermScore(std::string_view token, std::string_view text, bool fuzzy) {
    if (token == text)
        return 64;
    const auto pos = text.find(token);
    if (pos != text.npos) {
        for (auto start = pos; start != text.npos; start = text.find(token, start + 1))
            if (start == 0 || !ui_logic::word(text[start - 1]))
                return 48;
        return 32;
    }
    if (!fuzzy || token.size() < 3)
        return 0;
    int best = 0;
    for (std::size_t i = 0; i < text.size();) {
        if (!ui_logic::word(text[i])) {
            ++i;
            continue;
        }
        const auto start = i++;
        while (i < text.size() && ui_logic::word(text[i]))
            ++i;
        if (i - start >= token.size())
            best = std::max(best, ui_logic::fuzzy(token, text.substr(start, i - start)));
    }
    return best > 0 ? std::clamp(best / 8, 1, 16) : 0;
}

std::string_view settingsAliases(std::string_view name) {
    static constexpr std::pair<std::string_view, std::string_view> aliases[] = {
        {"Interface scale", "zoom ui size"},
        {"Message text scale", "zoom font size"},
        {"Keyboard shortcuts", "keybinds keybindings hotkeys"},
        {"Spelling & prediction", "spellcheck dictionary"},
        {"Predict words", "autocomplete suggestions"},
        {"Fools", "ignore block mute rules nickname treatment"},
        {"Direct message layout", "dm query private bubbles"},
        {"Channel message layout", "two-line bubbles"},
        {"Message spacing (px)", "gap vertical density line spacing"},
        {"Chat clock", "timestamp time 12-hour 24-hour"},
        {"Date divider format", "day separator calendar"},
        {"Reduced motion", "animation accessibility"},
        {"Join, quit & nickname changes", "presence rows leave part events"},
        {"Smooth blink fade (ms)", "cursor blink speed"},
        {"Typing sounds", "composer keyboard tap keypress audio space backspace delete"},
        {"Chat summaries", "summary summarize ai acp omp"},
        {"Retention days (1–3650)", "scrollback keep messages"},
        {"Reset BlastIRC…", "factory reset erase all data"},
    };
    for (const auto &[label, terms] : aliases)
        if (name == label)
            return terms;
    return {};
}

template <class Range> std::string joined(const Range &values) {
    std::string result;
    for (const auto &value : values) {
        if (!result.empty())
            result += ", ";
        result += value;
    }
    return result;
}

std::vector<std::string> installedFonts() {
    std::vector<std::string> result;
    FcPattern *pattern = FcPatternCreate();
    FcObjectSet *objects = FcObjectSetBuild(FC_FAMILY, nullptr);
    if (pattern && objects) {
        if (FcFontSet *fonts = FcFontList(nullptr, pattern, objects)) {
            for (int i = 0; i < fonts->nfont; ++i) {
                FcChar8 *family = nullptr;
                for (int n = 0;
                     FcPatternGetString(fonts->fonts[i], FC_FAMILY, n, &family) == FcResultMatch;
                     ++n)
                    result.emplace_back(reinterpret_cast<const char *>(family));
            }
            FcFontSetDestroy(fonts);
        }
    }
    if (objects)
        FcObjectSetDestroy(objects);
    if (pattern)
        FcPatternDestroy(pattern);
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

bool colorValid(std::string_view color) {
    if (color.size() != 7 || color.front() != '#')
        return false;
    return std::all_of(color.begin() + 1, color.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
}

// Choose the responsive orientation inside native layout, before the enclosing
// ScrollView resolves a reveal request against the resulting control positions.
class BindingRow final : public Flex {
    void adapt(float availableWidth) {
        const auto *current = static_cast<const Flex *>(children()[0].get());
        const auto *actions = static_cast<const Flex *>(children()[1].get());
        // Non-wrapping Flex divides positive grow shares equally before min clamping.
        const bool stacked =
            availableWidth < 2 * std::max(current->minWidth(), actions->minWidth()) + gap();
        setDirection(stacked ? FlexDirection::Vertical : FlexDirection::Horizontal);
        setAlign(stacked ? FlexAlign::Stretch : FlexAlign::End);
    }

    LayoutSize doMeasure(Renderer &renderer, const LayoutConstraints &constraints) override {
        if (constraints.hasMaxWidth)
            adapt(constraints.maxWidth);
        return Flex::doMeasure(renderer, constraints);
    }

    void doArrange(Renderer &renderer, const LayoutRect &rect) override {
        adapt(rect.width);
        Flex::doArrange(renderer, rect);
    }
};

class ProfileAvatar final : public Node {
  public:
    ProfileAvatar() {
        setHitTestVisible(false);
        auto plate = std::make_unique<Box>();
        background = plate.get();
        background->setHitTestVisible(false);
        addChild(std::move(plate));
        auto picture = std::make_unique<Image>();
        image = picture.get();
        image->setHitTestVisible(false);
        addChild(std::move(picture));
        auto caption = std::make_unique<Label>();
        initials = caption.get();
        initials->setHitTestVisible(false);
        initials->setFontWeight(FontWeight::Bold);
        addChild(std::move(caption));
    }

    void sync(const Model &model, const std::string &nick, const std::string &server,
              std::string_view path, float scale) {
        const bool shown = model.settings.avatars && model.settings.avatarStyle != "none";
        setVisible(shown);
        setParticipatesInLayout(shown);
        extent = 40 * std::max(.1f, scale);
        setSize(extent, extent);
        if (avatarPath != path) {
            avatarPath = path;
            markLayoutDirty();
        }
        if (name != nick) {
            name.assign(nick);
            initials->setText(nativeAvatarInitials(nick));
            markLayoutDirty();
        }
        const auto network = model.networks.find(server);
        const auto mapping = network == model.networks.end()
                                 ? std::string_view{"rfc1459"}
                                 : std::string_view{network->second.caseMapping};
        if (caseMapping != mapping) {
            caseMapping.assign(mapping);
            markLayoutDirty();
        }
        const bool sprite = model.settings.avatarStyle == "sprite";
        if (sprite != useSprite) {
            useSprite = sprite;
            markLayoutDirty();
        }
        const auto color = nickColor(model, nick, server);
        if (bodyColor != color) {
            bodyColor = color;
            markLayoutDirty();
        }
        const auto fill = themeForegroundColor("surface_container_high");
        background->setFill(fill);
        initials->setColor(themePairedForeground(fill, color));
        initials->setFontFamily(themeUiFont().family);
        initials->setFontFeatures(themeUiFont().features);
        initials->setFontSize(17 * scale);
    }

  private:
    LayoutSize doMeasure(Renderer &, const LayoutConstraints &constraints) override {
        return constraints.constrain(LayoutSize{.width = extent, .height = extent});
    }

    void doLayout(Renderer &renderer) override {
        const int pixels = std::max(1, int(std::ceil(extent * renderer.renderScale())));
        if (loadedPath != avatarPath || (loadedSize != pixels && !avatarPath.empty())) {
            loadedPath = avatarPath;
            loadedSize = pixels;
            loadChannelAvatarRaster(*image, renderer, avatarPath, pixels);
            loaded = false;
        }
        const bool remote = !avatarPath.empty() && image->hasImage() && !loaded;
        if (!remote && useSprite && (!loaded || loadedNick != name ||
                                     loadedMapping != caseMapping || loadedColor != bodyColor)) {
            image->clear(renderer);
            setFoundryAvatar(*image, renderer, name, bodyColor, caseMapping);
            loaded = true;
            loadedNick = name;
            loadedMapping = caseMapping;
            loadedColor = bodyColor;
        }
        const bool picture = remote || (useSprite && image->hasImage());
        image->setVisible(picture);
        initials->setVisible(!picture);
        const float radius = nativeAvatarRadius(std::min(width(), height()));
        background->setSize(width(), height());
        background->setRadius(radius);
        image->setRadius(radius);
        image->setSize(width(), height());
        if (picture)
            image->layout(renderer);
        else
            placement.place(*initials, renderer, 0, 0, width(), height());
    }

    Box *background = nullptr;
    Image *image = nullptr;
    Label *initials = nullptr;
    NativeAvatarLabelPlacement placement;
    std::string name, caseMapping, loadedNick, loadedMapping;
    std::string avatarPath, loadedPath;
    int loadedSize = 0;
    Color bodyColor{}, loadedColor{};
    float extent = 40;
    bool useSprite = false, loaded = false;
};

void refreshFonts(Node &node) {
    if (dynamic_cast<ProfileAvatar *>(&node))
        return;
    if (auto *input = dynamic_cast<Input *>(&node)) {
        input->setFontFamily(themeUiFont().family);
        input->setFontFeatures(themeUiFont().features);
        input->setFontWeight(themeUiFont().weight);
    } else if (auto *label = dynamic_cast<Label *>(&node)) {
        label->setFontFamily(themeUiFont().family);
        label->setFontFeatures(themeUiFont().features);
        label->setFontWeight(themeUiFont().weight);
    }
    for (const auto &child : node.children())
        refreshFonts(*child);
}

std::string certificateEndpoint(const TlsCertificate &certificate) {
    return (certificate.host.find(':') == std::string::npos ? certificate.host
                                                            : "[" + certificate.host + "]") +
           ":" + std::to_string(certificate.port);
}

std::pair<std::string_view, const ServerConfig *> findCertificateReview(const Model &model,
                                                                        std::string_view name) {
    const auto profile = std::find_if(model.servers.begin(), model.servers.end(),
                                      [&](const auto &entry) { return entry.name == name; });
    if (profile == model.servers.end())
        return {};
    auto endpoint = profile;
    if (!profile->sojuParent.empty()) {
        endpoint = std::find_if(model.servers.begin(), model.servers.end(), [&](const auto &entry) {
            return entry.name == profile->sojuParent && entry.sojuAccount;
        });
    }
    if (endpoint == model.servers.end() || !endpoint->tls)
        return {};
    const auto failed = [&](const std::string &key) -> std::string_view {
        const auto runtime = model.networks.find(key);
        if (runtime == model.networks.end() || runtime->second.state != "Failed" ||
            runtime->second.retrying)
            return {};
        const auto &certificate = runtime->second.certificateChallenge;
        return certificate && certificate->matches(endpoint->host, endpoint->port)
                   ? std::string_view(runtime->first)
                   : std::string_view{};
    };
    const auto review = failed(profile->name);
    return {!review.empty() || endpoint == profile ? review : failed(endpoint->name), &*endpoint};
}
} // namespace

std::string_view Dialogs::certificateReviewNetwork(const Model &model, std::string_view name) {
    return findCertificateReview(model, name).first;
}

struct Dialogs::Impl {
    enum class Tab { Appearance, Keys, Chat, Fx, Sounds, Servers, Identities, Data };
    static constexpr const char *tabNames[] = {
        "Appearance", "Keyboard shortcuts", "Chat",       "Effects",
        "Sounds",     "Networks",           "Identities", "Data & Storage"};
    enum class MetricKind {
        Flex,
        Section,
        Label,
        Button,
        Input,
        ProfileInput,
        Toggle,
        Slider,
        Select,
        Scroll,
        Panel
    };
    struct Metric {
        Node *node;
        MetricKind kind;
        float font = Style::fontSizeBody, gap = 0, top = 0, right = 0, bottom = 0, left = 0;
        float minWidth = 0, minHeight = 0, maxWidth = 0, maxHeight = 0;
        bool explicitBold = false;
    };
    Dialogs &owner;
    Model &model;
    std::function<void(std::string)> execute;
    struct DccCard {
        Flex *body = nullptr;
        Label *heading = nullptr, *status = nullptr;
        std::array<Button *, 7> actions{};
        DccState state = DccState::Complete;
        uint64_t revision = 0, bytes = 0;
        std::string detail, tls, address;
        uint16_t port = 0;
        bool firstPeer = false, nonPublic = false;
    };
    std::map<uint64_t, DccCard> dccCards;
    platform::FilePicker dccPicker;
    platform::PickedFile dccFile;
    std::string dccServer, dccPeer, dccFolder, dccAddress, dccPort, dccListenPeer;
    uint64_t dccGeneration = 0;
    bool dccSecure = false, dccPassive = false, dccPicking = false;
    Flex *dccList = nullptr;
    Label *dccEmpty = nullptr, *dccPicked = nullptr;
    Button *dccChoose = nullptr, *dccSend = nullptr;
    InputDispatcher *dispatcher = nullptr;
    InputDispatcher::TabFocusSnapshot returnFocus;
    InputArea *confirmReturnFocus = nullptr;
    InputArea *blocker = nullptr;
    Box *dim = nullptr;
    Box *panel = nullptr;
    Box *openingPanel = nullptr;
    AnimationManager::Id openingAnimation = 0;
    Flex *chrome = nullptr;
    ScrollView *scroll = nullptr;
    RovingListNavHost *categoryNavigation = nullptr;
    ScrollView *navigation = nullptr;
    Input *settingsSearch = nullptr;
    ScrollView *settingsResults = nullptr;
    Label *resultsHeading = nullptr, *resultsHint = nullptr;
    std::vector<Button *> resultRows;
    std::vector<std::pair<int, std::size_t>> rankedTargets;
    std::size_t selectedResult = 0;
    bool indexingSettings = false, searchingSettings = false;
    std::string currentSection;
    std::string statusSnapshot;
    enum class ChatSummaryStage { Loading, Ready, Failed };
    ChatSummaryStage chatSummaryStage = ChatSummaryStage::Loading;
    bool chatSummaryFocused = false;
    Label *chatSummaryStatus = nullptr, *chatSummaryCount = nullptr, *chatSummaryCopied = nullptr;
    Flex *chatSummaryProgress = nullptr, *chatSummaryFooter = nullptr;
    Spinner *chatSummarySpinner = nullptr;
    Button *chatSummaryClose = nullptr, *chatSummaryCopy = nullptr, *chatSummarySelect = nullptr;
    Input *chatSummaryResult = nullptr, *chatSummaryTopicField = nullptr;
    std::string chatSummaryMarkdown;
    std::function<void(std::string)> chatSummaryTopicSubmit;
    std::unique_ptr<ChatSummaryRequest> chatAgentTest;
    Button *chatAgentTestButton = nullptr;
    Label *chatAgentTestStatus = nullptr;
    Input *chatAgentModelInput = nullptr;
    Select *chatAgentModelPicker = nullptr;
    std::vector<ChatSummaryModel> chatAgentModels;
    std::string currentSectionId, selectedSection;
    struct SettingsSection {
        std::string id, title;
        Tab category;
        Node *node;
    };
    struct TreeEntry {
        Tab category;
        std::string section;
        Button *button;
    };
    std::vector<SettingsSection> sections;
    std::vector<TreeEntry> treeEntries;
    std::vector<std::pair<Tab, std::string>> compactEntries;
    std::array<bool, std::size(tabNames)> expanded{true};
    struct SettingMetadata {
        Tab category;
        std::string id, label, key, pathKey, aliases, section, caption;
    };
    struct SearchTarget : SettingMetadata {
        Node *node;
    };
    std::vector<SearchTarget> searchTargets;
    // Closed Settings keeps only metadata. Live Settings always uses the current control tree.
    struct SettingsCatalogPage {
        std::uint64_t shape = 0;
        std::vector<SettingMetadata> targets;
    };
    std::array<SettingsCatalogPage, std::size(tabNames)> settingsCatalog;
    bool catalogOnly = false;
    static constexpr std::size_t visibleSettingsResults = 20;
    std::array<Flex *, std::size(tabNames)> categoryPages{};
    struct FoolEditor {
        Input *nick = nullptr;
        Select *network = nullptr, *treatment = nullptr;
        Button *apply = nullptr, *remove = nullptr, *cancel = nullptr;
        Label *error = nullptr;
        Flex *list = nullptr;
        std::vector<std::string> scopes;
        std::optional<std::size_t> editing;
    } foolEditor;
    struct BindingControls {
        Input *field;
        Label *warning;
    };
    std::map<std::string, BindingControls> bindingControls;
    Label *bindingConflicts = nullptr;
    std::map<std::string, std::string> lastConflictBindings;
    Select *categoryPicker = nullptr;
    Label *detailTitle = nullptr, *settingsScope = nullptr;
    Label *topicTitle = nullptr;
    struct ProfileCard {
        Flex *body = nullptr;
        Label *nick = nullptr;
        ProfileAvatar *avatar = nullptr;
        std::array<Flex *, 5> groups{};
        std::array<Input *, 15> fields{};
    };
    std::vector<ProfileCard> profileCards;
    Input *profileLoading = nullptr, *profileError = nullptr;
    Input *privateNote = nullptr, *privateNoteStatus = nullptr;
    std::optional<std::string> pendingPrivateNote;
    std::string profileRequest;
    std::uint64_t profileRevision = 0;
    Button *recordingButton = nullptr;
    Input *recordingField = nullptr;
    std::string recordingName, recordedStrokes;
    Flex *page = nullptr;
    Label *feedback = nullptr;
    Label *applicationStatus = nullptr;
    Label *motionStatus = nullptr;
    Label *soundStatus = nullptr;
    Label *cursorStatus = nullptr;
    Label *identityScope = nullptr;
    Button *connectButton = nullptr;
    Button *certificateReview = nullptr;
    Input *certificatePort = nullptr;
    Flex *certificateTrust = nullptr;
    Label *certificateFingerprint = nullptr;
    Button *saveButton = nullptr;
    std::string lastApplicationStatus;
    std::uint64_t pendingSaveRequest = 0;
    bool closeAfterSave = false;
    bool saveFeedbackActive = false;
    struct DataAction {
        std::string_view token, button, title, message, result;
    };
    const DataAction *pendingData = nullptr;
    struct SetupDraft {
        Identity identity;
        ServerConfig server;
        std::string port = "6697", channels, shared, credentialHost;
        bool advanced = false;

        void bindCredentials() {
            if (!shared.empty() || !server.password.empty() || !identity.password.empty() ||
                !identity.certificate.empty() || !identity.key.empty() ||
                (server.sojuAccount && !identity.username.empty()))
                credentialHost = server.host;
            else
                credentialHost.clear();
        }
    };
    std::array<SetupDraft, 3> setup;
    bool setupSoju = false, setupCustom = false, setupFromSettings = false;
    Button *setupConnect = nullptr;
    Input *setupPort = nullptr, *setupNick = nullptr, *setupHost = nullptr, *setupUser = nullptr;

    bool setupOpen() const { return mode == "first-run" || mode == "add-connection"; }
    SetupDraft &currentSetup() { return setup[setupSoju ? 2 : setupCustom ? 1 : 0]; }
    Label *themeStatus = nullptr, *backgroundBlurStatus = nullptr;
    Select *networkPicker = nullptr;
    Select *identityPicker = nullptr;
    Select *networkIdentityPicker = nullptr;
    std::vector<std::pair<Label *, std::size_t>> identityScopes;
    struct SharedIdentityField {
        Input *control;
        std::size_t index;
        std::string Identity::*member;
    };
    std::vector<SharedIdentityField> sharedIdentityFields;
    Box *confirmPanel = nullptr;
    Flex *confirmChrome = nullptr;
    Label *confirmTitle = nullptr;
    Label *confirmMessage = nullptr;
    Button *confirmAccept = nullptr;
    Button *confirmCancel = nullptr;
    std::function<void()> confirmAction;
    std::function<bool()> confirmCurrent;
    std::string mode, confirmation, nick, searchQuery, searchBuffer;
    bool setupLink = false;
    CollectionFilter globalSearchFilters, activityFilters;
    std::string activityKind = "All activity";
    std::string topicBuffer, editedTopic;
    std::string categoryTarget, categoryName;
    bool renamingCategory = false;
    std::string toolsBuffer, toolsServer, toolsTarget, serviceNick = "ChanServ";
    std::string moderationBuffer, moderationNick, moderationOperation, moderationMask, kickReason;
    std::string moderationServer;
    std::uint64_t moderationGeneration = 0;
    std::string moderationAccount;
    double moderationArrived = 0;
    std::uint64_t toolsGeneration = 0, toolsRevision = 0;
    Label *toolsIdentity = nullptr, *toolsStatus = nullptr, *modesStatus = nullptr;
    Button *requestOperator = nullptr, *moderationReview = nullptr;
    struct ToolsListControls {
        Flex *group = nullptr;
        Label *status = nullptr;
        Button *refresh = nullptr, *add = nullptr, *remove = nullptr;
        Select *selection = nullptr;
        std::string mask, selected;
        std::vector<ChannelMask> entries;
    };
    std::array<ToolsListControls, channelListKinds.size()> toolsLists;
    ChannelDirectoryState directoryRendered;
    std::string directoryNameFilter, directoryTopicFilter, directoryUsersFilter;
    Label *directoryStatus = nullptr, *directoryTopic = nullptr;
    Select *directorySelection = nullptr;
    Button *directoryJoin = nullptr, *directoryRefresh = nullptr;
    Button *directoryPrevious = nullptr, *directoryNext = nullptr;
    std::vector<size_t> directoryMatches;
    size_t directoryOffset = 0, directorySelected = size_t(-1);
    static constexpr size_t directoryPageSize = 50;
    std::uint64_t toolsRenderedRevision = ~std::uint64_t{};
    bool toolsRenderedLive = false, toolsRenderedSelf = false;
    std::string toolsRenderedNick, toolsRenderedPrefix, toolsRenderedSupport, toolsRenderedGroups;
    std::array<Toggle *, 4> modeToggles{};
    bool directoryLive = false;
    std::vector<std::string> toolsMemberNames;
    std::string toolsLookupNick, toolsLookupMapping;
    std::size_t toolsSelfIndex = std::size_t(-1);
    std::string configMessage, recoveryMessage, fontFamily, fontFeatures;
    FontWeight fontWeight = FontWeight::Normal;
    std::string lastThemeSource, lastGeometry, lastDialog;
    Tab tab = Tab::Appearance;
    std::size_t serverIndex = 0, identityIndex = 0;
    std::string sojuEditId;
    std::string sojuEditParent;
    std::shared_ptr<std::string> displayedServer;
    std::map<std::string, std::string> pendingAddresses;
    std::map<std::string, std::string> sojuEditAttributes, sojuEditChanges;
    Label *sojuStatus = nullptr;
    Label *connectionStatus = nullptr;
    bool sojuEditMode = false;
    Button *sojuSubmit = nullptr;
    std::vector<Button *> sojuMutationButtons;
    struct NetworkOption {
        std::string key, caption, parentCaption;
    };
    std::vector<NetworkOption> networkOptions;
    bool fontsLoaded = false;
    float zoom = 1;
    float appliedZoom = 0, appliedCorners = -1;
    bool metricsDirty = true;
    float geometryX = -1, geometryY = -1, geometryWidth = -1, geometryHeight = -1;
    std::vector<std::string> fonts;
    std::set<Input *> invalidFields;
    std::vector<Metric> metrics;
    // Detached controls survive their own callbacks; destruction happens after native dispatch.
    std::vector<std::unique_ptr<Node>> retired;

    Impl(Dialogs &owner_, Model &model_, std::function<void(std::string)> execute_,
         bool catalogOnly_ = false)
        : owner(owner_), model(model_), execute(std::move(execute_)), catalogOnly(catalogOnly_) {
        if (catalogOnly) {
            mode = "settings";
            return;
        }
        auto shade = std::make_unique<Box>();
        dim = shade.get();
        dim->setFill(rgba(0, 0, 0, .58f));
        dim->setHitTestVisible(false);
        owner.addChild(std::move(shade));
        auto catchInput = std::make_unique<InputArea>();
        blocker = catchInput.get();
        blocker->setFocusable(true);
        blocker->setTabStop(false);
        blocker->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT, BTN_RIGHT, BTN_MIDDLE}));
        blocker->setOnAxisHandler([](const InputArea::PointerData &) { return true; });
        owner.addChild(std::move(catchInput));
        makeConfirmation();
        owner.setVisible(false);
        owner.setHitTestVisible(false);
        owner.setParticipatesInLayout(false);
        owner.setExcludeSubtreeFromTabOrder(true);
        captureStartupMessages();
        if (auto found = model.settings.workspace.find("native_dialog");
            found != model.settings.workspace.end())
            lastDialog = found->second;
        if (auto found = model.settings.workspace.find("native_dialog_rect");
            found != model.settings.workspace.end())
            lastGeometry = found->second;
        if (!configMessage.empty())
            open("config-error");
        else if (!recoveryMessage.empty())
            open("recovery");
        else if (model.firstRun)
            open("first-run");
    }

    void captureStartupMessages() {
        auto captureConfig = [this](const std::string &text) {
            if (text.starts_with("Configuration was not loaded;") ||
                text.starts_with("Configuration errors must be fixed before saving;"))
                configMessage = text;
        };
        captureConfig(model.status);
        for (const auto &[id, buffer] : model.buffers) {
            (void)id;
            for (const auto &message : buffer.messages) {
                if (message.nick != "BlastIRC" || !message.presence ||
                    !message.id.starts_with("local:"))
                    continue;
                if (buffer.kind == "server")
                    captureConfig(message.text);
                if (!message.history &&
                    message.text.starts_with("Send not confirmed; text restored to draft — "
                                             "Previous session ended before confirmation")) {
                    if (!recoveryMessage.empty())
                        recoveryMessage += '\n';
                    recoveryMessage += buffer.title + ": " + message.text;
                }
            }
        }
        if (recoveryMessage.empty() &&
            model.status == "Send failed: Previous session ended before confirmation")
            recoveryMessage = model.status;
    }

    void track(Node *node, MetricKind kind) {
        Metric metric{node, kind};
        if (auto *flex = dynamic_cast<Flex *>(node); flex && kind != MetricKind::Toggle) {
            metric.gap = flex->gap();
            metric.top = flex->paddingTop();
            metric.right = flex->paddingRight();
            metric.bottom = flex->paddingBottom();
            metric.left = flex->paddingLeft();
            metric.minWidth = flex->minWidth();
            metric.minHeight = flex->minHeight();
            metric.maxWidth = flex->maxWidth();
            metric.maxHeight = flex->maxHeight();
        }
        if (kind == MetricKind::Label)
            metric.font = static_cast<Label *>(node)->fontSize();
        else if (kind == MetricKind::Button)
            metric.font = static_cast<Button *>(node)->label()->fontSize();
        metrics.push_back(metric);
        metricsDirty = true;
        fontFamily.clear();
    }

    void padding(Flex &node, float value) {
        node.setPadding(value);
        for (auto &metric : metrics)
            if (metric.node == &node) {
                metric.top = metric.right = metric.bottom = metric.left = value;
                metricsDirty = true;
                return;
            }
    }

    void forgetMetrics(Node *subtree) {
        std::erase_if(metrics, [subtree](const Metric &metric) {
            for (Node *node = metric.node; node; node = node->parent())
                if (node == subtree)
                    return true;
            return false;
        });
    }

    void applyMetrics() {
        const float corners = themeCornerRadius();
        if (!metricsDirty && appliedZoom == zoom && appliedCorners == corners)
            return;
        for (const auto &metric : metrics) {
            if (auto *flex = dynamic_cast<Flex *>(metric.node);
                flex && metric.kind != MetricKind::Toggle) {
                flex->setGap(metric.gap * zoom);
                flex->setPadding(metric.top * zoom, metric.right * zoom, metric.bottom * zoom,
                                 metric.left * zoom);
                flex->setMinWidth(metric.minWidth * zoom);
                flex->setMinHeight(metric.minHeight * zoom);
                flex->setMaxWidth(metric.maxWidth * zoom);
                flex->setMaxHeight(metric.maxHeight * zoom);
            }
            switch (metric.kind) {
            case MetricKind::Flex:
                break;
            case MetricKind::Section:
                static_cast<Flex *>(metric.node)->setCardStyle(zoom);
                break;
            case MetricKind::Label:
                static_cast<Label *>(metric.node)->setFontSize(metric.font * zoom);
                break;
            case MetricKind::Button: {
                auto *control = static_cast<Button *>(metric.node);
                control->setFontSize(metric.font * zoom);
                control->setRadius(corners);
                const bool listRow =
                    control->parent() == categoryNavigation ||
                    (settingsResults && control->parent() == settingsResults->content());
                const float height = listRow ? Style::controlHeightSm : Style::controlHeight;
                control->setControlHeight(std::max(32.f, height * zoom));
                break;
            }
            case MetricKind::Input:
            case MetricKind::ProfileInput: {
                auto *control = static_cast<Input *>(metric.node);
                control->setFontSize(Style::fontSizeBody * zoom);
                control->setControlHeight(std::max(32.f, Style::controlHeight * zoom));
                control->setHorizontalPadding(Style::spaceMd * zoom);
                control->setFrameRadius(corners);
                if (metric.kind == MetricKind::ProfileInput) {
                    const float height = mode == "status-details" ? 200.f : 72.f;
                    control->setSize(control->width(), height * zoom);
                }
                break;
            }
            case MetricKind::Toggle:
                // Native Toggle::setScale changes track/thumb metrics, not Node's transform.
                static_cast<Toggle *>(metric.node)
                    ->setScale(std::max(
                        32.f / (Style::toggleThumbSizeMd + 2 * Style::toggleInsetMd), zoom));
                break;
            case MetricKind::Slider: {
                auto *control = static_cast<Slider *>(metric.node);
                control->setTrackHeight(Style::sliderTrackHeight * zoom);
                control->setThumbSize(Style::sliderThumbSize * zoom);
                control->setControlHeight(std::max(32.f, Style::controlHeight * zoom));
                break;
            }
            case MetricKind::Select: {
                auto *control = static_cast<Select *>(metric.node);
                control->setFontSize(Style::fontSizeBody * zoom);
                control->setControlHeight(std::max(32.f, Style::controlHeight * zoom));
                control->setHorizontalPadding(Style::spaceMd * zoom);
                control->setGlyphSize(14 * zoom);
                control->setRadius(corners);
                break;
            }
            case MetricKind::Scroll: {
                auto *control = static_cast<ScrollView *>(metric.node);
                if (control == navigation)
                    control->setSize(288.f * zoom, 0.f);
                control->setContentScale(zoom);
                control->setRadius(corners);
                break;
            }
            case MetricKind::Panel: {
                auto *control = static_cast<Box *>(metric.node);
                control->setRadius(corners);
                control->setBorder(colorSpecFromRole(ColorRole::OutlineVariant),
                                   Style::borderWidth * zoom);
                break;
            }
            }
        }
        appliedZoom = zoom;
        appliedCorners = corners;
        metricsDirty = false;
    }

    std::unique_ptr<Flex> column(float gap = 10, MetricKind kind = MetricKind::Flex) {
        auto result = std::make_unique<Flex>();
        result->setDirection(FlexDirection::Vertical);
        result->setAlign(FlexAlign::Stretch);
        result->setFillWidth(true);
        result->setGap(gap);
        track(result.get(), kind);
        return result;
    }

    Flex *row(Flex &parent, bool wrap = true) {
        auto result = std::make_unique<Flex>();
        auto *ptr = result.get();
        result->setDirection(FlexDirection::Horizontal);
        result->setAlign(FlexAlign::Center);
        result->setFillWidth(true);
        result->setGap(8);
        result->setWrap(wrap);
        track(ptr, MetricKind::Flex);
        parent.addChild(std::move(result));
        return ptr;
    }

    Label *label(Flex &parent, std::string_view text, bool heading = false) {
        auto result = std::make_unique<Label>();
        auto *ptr = result.get();
        result->setText(text);
        result->setUseMarkup(false);
        result->setMaxLines(0);
        result->setFontSize(heading ? 18 : 14);
        result->setFontFamily(themeUiFont().family);
        result->setFontFeatures(themeUiFont().features);
        result->setColor(colorSpecFromRole(
            mode == "settings" && !heading ? ColorRole::OnSurfaceVariant : ColorRole::OnSurface));
        track(ptr, MetricKind::Label);
        metrics.back().explicitBold = heading;
        if (heading)
            result->setFontWeight(FontWeight::Bold);
        parent.addChild(std::move(result));
        return ptr;
    }

    Button *button(Flex &parent, std::string_view text, std::function<void()> callback,
                   ButtonVariant variant = ButtonVariant::Default, std::string_view id = {}) {
        auto result = std::make_unique<Button>();
        auto *ptr = result.get();
        result->setText(text);
        result->setVariant(variant);
        result->setOpaqueSurface(true);
        result->setOnClick(std::move(callback));
        track(ptr, MetricKind::Button);
        if (&parent != categoryNavigation)
            indexSetting(text, ptr, &parent, id);
        parent.addChild(std::move(result));
        return ptr;
    }

    void addSettingsTarget(Tab category, std::string_view name, std::string_view sectionId,
                           std::string_view sectionTitle, Node *node, std::string_view key) {
        const std::string_view categoryName = tabNames[std::size_t(category)];
        auto path = std::string(categoryName);
        if (!sectionTitle.empty())
            path += " / " + std::string(sectionTitle);
        auto caption = std::string(name);
        if (node != categoryPages[std::size_t(category)])
            caption += " · " + (name == sectionTitle ? std::string(categoryName) : path);
        auto id = std::to_string(std::size_t(category)) + "/" + std::string(sectionId) + "/";
        if (!key.empty())
            id += key;
        else
            id += "label:" + std::string(name);
        searchTargets.push_back(
            {{category, std::move(id), std::string(name), settingsSearchKey(name),
              settingsSearchKey(path), std::string(settingsAliases(name)), std::string(sectionId),
              std::move(caption)},
             node});
    }

    void indexSetting(std::string_view name, Node *node, Node *parent = nullptr,
                      std::string_view key = {}) {
        if (!indexingSettings || name == "Record" || name == "Reset")
            return;
        if (parent == page) {
            addSettingsTarget(tab, name, "", "", node, key);
            return;
        }
        for (auto *ancestor = parent; ancestor; ancestor = ancestor->parent())
            for (const auto &section : sections)
                if (section.node == ancestor) {
                    addSettingsTarget(tab, name, section.id, section.title, node, key);
                    return;
                }
        addSettingsTarget(tab, name, currentSectionId, currentSection, node, key);
    }

    void revealSetting(Tab category, std::string_view section, Node *node) {
        if (section.empty())
            expanded[std::size_t(category)] = true;
        chooseLocation(category, std::string(section));
        if (dispatcher) {
            const bool isPage = node == categoryPages[std::size_t(tab)] ||
                                std::ranges::any_of(sections, [node](const auto &section) {
                                    return section.node == node;
                                });
            auto *focus = isPage ? nullptr : dispatcher->firstTabFocusUnder(node);
            if (!focus)
                focus = navigation->visible() ? categoryNavigation->focusArea()
                                              : dispatcher->firstTabFocusUnder(categoryPicker);
            dispatcher->setFocus(focus);
        }
        auto *row = node;
        if (dynamic_cast<Input *>(row) || dynamic_cast<Toggle *>(row) ||
            dynamic_cast<Slider *>(row) || dynamic_cast<Select *>(row))
            row = row->parent();
        scroll->requestScrollIntoView(row);
    }

    void jumpToSetting(std::size_t result) {
        if (result >= std::min(rankedTargets.size(), visibleSettingsResults))
            return;
        const auto &target = searchTargets[rankedTargets[result].second];
        revealSetting(target.category, target.section, target.node);
    }

    void selectSettingsResult(std::size_t index) {
        if (index >= std::min(rankedTargets.size(), visibleSettingsResults))
            return;
        auto *row = resultRows[index];
        if (index != selectedResult) {
            auto *previous = resultRows[selectedResult];
            previous->setSelected(false);
            previous->setTabStop(false);
            row->setSelected(true);
            row->setTabStop(true);
            selectedResult = index;
            if (dispatcher && dispatcher->focusedArea() == previous->inputArea())
                dispatcher->setFocus(row->inputArea());
        }
        settingsResults->requestScrollIntoView(row);
    }

    bool moveSettingsResult(std::uint32_t sym, std::uint32_t modifiers) {
        if (!searchingSettings)
            return false;
        const int step = emacsListStep(sym, modifiers);
        const bool up = step < 0 || (!modifiers && sym == XKB_KEY_Up);
        const bool down = step > 0 || (!modifiers && sym == XKB_KEY_Down);
        if (!up && !down)
            return false;
        if (up && selectedResult)
            selectSettingsResult(selectedResult - 1);
        else if (down)
            selectSettingsResult(selectedResult + 1);
        return true;
    }

    bool settingAvailable(const SearchTarget &target) const {
        const auto *page = categoryPages[std::size_t(target.category)];
        for (auto *node = target.node; node && node != page; node = node->parent())
            if (!node->visible() && (target.section.empty() || node->parent() != page))
                return false;
        return true;
    }

    std::uint64_t settingsCatalogShape(Tab category) const {
        const auto pack = [](std::initializer_list<bool> flags) {
            std::uint64_t result = 0;
            for (const bool flag : flags)
                result = (result << 1) | flag;
            return result;
        };
        switch (category) {
        case Tab::Chat:
            return 2 * static_cast<std::uint64_t>(model.settings.uploads.provider) +
                   !model.settings.uploads.passwordRef.empty();
        case Tab::Sounds: {
            std::uint64_t mask = 0;
            for (const auto &entry : model.settings.cues) {
                const auto event = std::ranges::find(soundEvents, entry.first);
                if (event != soundEvents.end())
                    mask |= std::uint64_t{1} << (event - soundEvents.begin());
            }
            return mask;
        }
        case Tab::Servers: {
            if (model.servers.empty())
                return 0;
            const auto &server = model.servers[std::min(serverIndex, model.servers.size() - 1)];
            const auto identity =
                std::ranges::find(model.identities, server.identity, &Identity::name);
            return pack({true, server.sojuAccount, !server.sojuParent.empty(),
                         server.bouncer == "soju", server.bouncer.starts_with("soju"),
                         identity != model.identities.end(),
                         identity != model.identities.end() && !identity->passwordRef.empty(),
                         server.sasl.empty(), !server.passwordRef.empty(), server.proxy.has_value(),
                         pendingAddresses.contains(server.name),
                         !reviewableCertificate(server.name).empty(),
                         server.tls && server.trustedCertificate &&
                             server.trustedCertificate->matches(server.host, server.port),
                         sojuEditMode && sojuEditParent == server.name});
        }
        case Tab::Identities: {
            if (model.identities.empty())
                return 0;
            const auto &identity =
                model.identities[std::min(identityIndex, model.identities.size() - 1)];
            return pack({true, !identity.passwordRef.empty()});
        }
        default:
            return 0;
        }
    }

    void refreshSettingsCatalog() {
        for (std::size_t i = 0; i < settingsCatalog.size(); ++i) {
            const auto category = Tab(i);
            auto &catalog = settingsCatalog[i];
            const auto shape = settingsCatalogShape(category);
            if (!catalog.targets.empty() && catalog.shape == shape)
                continue;

            // Builders initialize detached controls; mutations are deferred to their callbacks.
            // No startup scan, panel attachment, dispatcher, or rendering is involved here.
            Impl probe(owner, model, {}, true);
            probe.tab = category;
            if (category == Tab::Servers && !model.servers.empty()) {
                probe.serverIndex = std::min(serverIndex, model.servers.size() - 1);
                const auto &server = model.servers[probe.serverIndex];
                if (pendingAddresses.contains(server.name))
                    probe.pendingAddresses.try_emplace(server.name);
                if (sojuEditMode && sojuEditParent == server.name) {
                    probe.sojuEditMode = true;
                    probe.sojuEditParent = server.name;
                    probe.sojuEditId = sojuEditId;
                }
                probe.pendingSaveRequest = pendingSaveRequest;
            }
            probe.identityIndex = identityIndex;
            auto body = probe.column(16);
            probe.page = probe.categoryPages[i] = body.get();
            probe.buildSettingsCategory();
            catalog.targets.clear();
            for (auto &target : probe.searchTargets)
                if (probe.settingAvailable(target))
                    catalog.targets.push_back(std::move(target));
            catalog.shape = shape;
        }
    }

    std::vector<SettingMatch> matchSettings(std::span<const std::string_view> terms) {
        std::vector<SettingMatch> matches;
        const auto score = [&](const SettingMetadata &target) {
            return terms.empty() ? 1
                                 : ui_logic::paletteScore(terms, target.label, target.pathKey,
                                                          target.aliases);
        };
        if (mode == "settings") {
            for (const auto &target : searchTargets)
                if (const int rank = score(target); rank > 0 && settingAvailable(target))
                    matches.push_back({target.id, target.caption, rank});
        } else {
            refreshSettingsCatalog();
            for (const auto &catalog : settingsCatalog)
                for (const auto &target : catalog.targets)
                    if (const int rank = score(target); rank > 0)
                        matches.push_back({target.id, target.caption, rank});
        }
        return matches;
    }

    void openSetting(std::string_view id) {
        if (pendingData || !confirmation.empty() || recordingButton ||
            (!mode.empty() && mode != "settings"))
            return;
        // A caller can pass a stale ID. Check the current catalog before opening anything.
        if (mode.empty()) {
            refreshSettingsCatalog();
            if (std::ranges::none_of(settingsCatalog, [id](const auto &catalog) {
                    return std::ranges::find(catalog.targets, id, &SettingMetadata::id) !=
                           catalog.targets.end();
                }))
                return;
            open("settings");
        }
        const auto target = std::ranges::find(searchTargets, id, &SettingMetadata::id);
        if (target != searchTargets.end() && settingAvailable(*target))
            revealSetting(target->category, target->section, target->node);
    }

    void filterSettings() {
        if (!settingsResults)
            return;
        const auto query = settingsSearchKey(settingsSearch->value());
        searchingSettings = !query.empty();
        rankedTargets.clear();
        if (searchingSettings) {
            std::vector<std::string_view> tokens;
            for (std::size_t start = 0; start < query.size();) {
                const auto end = query.find(' ', start);
                tokens.push_back(std::string_view(query).substr(start, end - start));
                if (end == query.npos)
                    break;
                start = end + 1;
            }
            for (std::size_t i = 0; i < searchTargets.size(); ++i) {
                const auto &target = searchTargets[i];
                int score = 0;
                for (const auto token : tokens) {
                    const int label = settingsTermScore(token, target.key, true);
                    const int alias = settingsTermScore(token, target.aliases, true);
                    const int path = settingsTermScore(token, target.pathKey, false);
                    const int best = std::max({label, alias ? alias / 2 + 5 : 0, path / 4});
                    if (!best) {
                        score = 0;
                        break;
                    }
                    score += best;
                }
                if (score && settingAvailable(target))
                    rankedTargets.emplace_back(score + (query == target.key ? 128 : 0), i);
            }
            std::ranges::sort(rankedTargets, [&](const auto &a, const auto &b) {
                if (a.first != b.first)
                    return a.first > b.first;
                const auto &left = searchTargets[a.second];
                const auto &right = searchTargets[b.second];
                if (left.category != right.category)
                    return left.category < right.category;
                return a.second < b.second;
            });
        }

        const auto count = std::min(rankedTargets.size(), visibleSettingsResults);
        resultsHeading->setText(count == 0 ? "No settings found"
                                : count < rankedTargets.size()
                                    ? "Top " + std::to_string(count) + " of " +
                                          std::to_string(rankedTargets.size()) + " matches"
                                    : std::to_string(count) + (count == 1 ? " match" : " matches"));
        resultsHint->setText(count ? "↑ / ↓ to move · Enter to open · Esc to clear"
                                   : "Try a shorter search or a category name.");
        settingsResults->cancelPendingScrollRequests();
        settingsResults->setScrollOffset(0);
        selectedResult = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const auto &caption = searchTargets[rankedTargets[i].second].caption;
            if (i == resultRows.size()) {
                auto *result = button(
                    *settingsResults->content(), caption, [this, i] { jumpToSetting(i); },
                    ButtonVariant::Ghost);
                result->setFillWidth(true);
                result->setMinWidth(0);
                result->setContentAlign(ButtonContentAlign::Start);
                result->inputArea()->setTabFocusKey("blastirc.settings.result." +
                                                    std::to_string(i));
                resultRows.push_back(result);
            }
            auto *result = resultRows[i];
            result->setText(caption);
            result->setTooltip(caption);
            result->setSelected(i == 0);
            result->setTabStop(i == 0);
        }
        for (std::size_t i = 0; i < resultRows.size(); ++i) {
            resultRows[i]->setVisible(i < count);
            resultRows[i]->setParticipatesInLayout(i < count);
        }
        settingsResults->setVisible(searchingSettings);
        settingsResults->setParticipatesInLayout(searchingSettings);
        settingsResults->setExcludeSubtreeFromTabOrder(!searchingSettings);
        scroll->setVisible(!searchingSettings);
        scroll->setParticipatesInLayout(!searchingSettings);
        scroll->setExcludeSubtreeFromTabOrder(searchingSettings);
        navigation->setExcludeSubtreeFromTabOrder(searchingSettings);
        categoryPicker->setExcludeSubtreeFromTabOrder(searchingSettings);
        updateSettingsHeader();
    }

    void clearSettingsSearch() {
        if (settingsSearch && !settingsSearch->value().empty()) {
            settingsSearch->setValue("");
            filterSettings();
        }
    }

    Flex *section(std::string_view id, std::string_view title, std::string_view description = {}) {
        auto group = column(12, MetricKind::Section);
        auto *body = group.get();
        currentSection = title;
        currentSectionId = id;
        if (mode == "settings")
            sections.push_back({std::string(id), std::string(title), tab, body});
        if (id != "data.reset")
            indexSetting(title, body, nullptr, "section");
        label(*body, title, true);
        if (!description.empty())
            label(*body, description)->setColor(colorSpecFromRole(ColorRole::OnSurfaceVariant));
        auto separator = std::make_unique<Flex>();
        separator->setFillWidth(true);
        separator->setMinHeight(1);
        separator->setMaxHeight(1);
        separator->setFill(colorSpecFromRole(ColorRole::OutlineVariant));
        separator->setHitTestVisible(false);
        track(separator.get(), MetricKind::Flex);
        body->addChild(std::move(separator));
        page->addChild(std::move(group));
        return body;
    }

    Input *text(Flex &parent, std::string_view name, std::string_view value,
                std::function<void(const std::string &)> changed, bool password = false,
                std::string_view id = {}) {
        auto group = column(4);
        if (!name.empty())
            label(*group, name)->setColor(colorSpecFromRole(ColorRole::OnSurface));
        auto result = std::make_unique<Input>();
        auto *ptr = result.get();
        if (!catalogOnly)
            result->setValue(value);
        result->setPasswordMode(password);
        result->setFontFamily(themeUiFont().family);
        result->setFontFeatures(themeUiFont().features);
        result->setClearButtonEnabled(!password);
        result->setMinLayoutWidth(0);
        result->setFlexGrow(1);
        if (setupOpen() && changed) {
            result->setOnChange([ptr, changed = std::move(changed)](const std::string &value) {
                ptr->setInvalid(false);
                changed(value);
            });
        } else {
            result->setOnChange(std::move(changed));
        }
        result->setOnFocusGain([this, unit = group.get()] {
            if (recordingButton)
                stopRecording(false);
            if (scroll)
                scroll->requestScrollIntoView(unit);
        });
        track(ptr, MetricKind::Input);
        if (!name.empty())
            indexSetting(name, ptr, &parent, id);
        group->addChild(std::move(result));
        parent.addChild(std::move(group));
        return ptr;
    }

    void integer(Flex &parent, std::string_view name, int value, int low, int high,
                 std::function<void(int)> changed) {
        auto *field = text(parent, name, std::to_string(value), {});
        field->setOnChange(
            [this, field, low, high, changed = std::move(changed)](const std::string &s) {
                int number = 0;
                const auto parsed = std::from_chars(s.data(), s.data() + s.size(), number);
                const bool valid = parsed.ec == std::errc{} && parsed.ptr == s.data() + s.size() &&
                                   number >= low && number <= high;
                field->setInvalid(!valid);
                if (valid) {
                    invalidFields.erase(field);
                    changed(number);
                } else {
                    invalidFields.insert(field);
                }
            });
    }

    Toggle *toggle(Flex &parent, std::string_view name, bool value,
                   std::function<void(bool)> changed) {
        auto *line = row(parent, false);
        auto *title = label(*line, name);
        title->setColor(colorSpecFromRole(ColorRole::OnSurface));
        title->setFlexGrow(1);
        auto result = std::make_unique<Toggle>();
        auto *ptr = result.get();
        result->setCheckedImmediate(value);
        result->setOnChange(std::move(changed));
        track(ptr, MetricKind::Toggle);
        indexSetting(name, ptr, &parent);
        line->addChild(std::move(result));
        return ptr;
    }

    Slider *slider(Flex &parent, std::string_view name, float value, double low, double high,
                   double step, std::function<void(float)> changed) {
        auto group = column(3);
        auto *line = row(*group, false);
        auto *title = label(*line, name);
        title->setColor(colorSpecFromRole(ColorRole::OnSurface));
        title->setFlexGrow(1);
        char display[40];
        std::snprintf(display, sizeof(display), "%.2f", double(value));
        auto *number = label(*line, display);
        number->setColor(colorSpecFromRole(ColorRole::OnSurface));
        number->setTextAlign(TextAlign::End);
        auto result = std::make_unique<Slider>();
        auto *ptr = result.get();
        result->setWheelAdjustEnabled(false);
        result->setRange(low, high);
        result->setStep(step);
        result->setValue(value);
        result->setFillWidth(true);
        result->setOnValueChanged([number, changed = std::move(changed)](double next) {
            changed(float(next));
            char display[40];
            std::snprintf(display, sizeof(display), "%.2f", next);
            number->setText(display);
        });
        track(ptr, MetricKind::Slider);
        indexSetting(name, ptr, &parent);
        group->addChild(std::move(result));
        parent.addChild(std::move(group));
        return ptr;
    }

    Select *select(Flex &parent, std::string_view name, std::vector<std::string> options,
                   std::string_view selected,
                   std::function<void(std::size_t, std::string_view)> changed) {
        auto group = column(4);
        label(*group, name)->setColor(colorSpecFromRole(ColorRole::OnSurface));
        auto result = std::make_unique<Select>();
        auto *ptr = result.get();
        const auto found = std::find(options.begin(), options.end(), selected);
        const auto index = std::size_t(found - options.begin());
        const bool hasSelection = found != options.end();
        result->setOptions(std::move(options));
        if (hasSelection)
            result->setSelectedIndexSilently(index);
        else {
            result->clearSelection();
            result->setPlaceholder(selected.empty() ? "Choose…" : selected);
        }
        result->setFillWidth(true);
        result->setOnSelectionChanged(std::move(changed));
        track(ptr, MetricKind::Select);
        indexSetting(name, ptr, &parent);
        group->addChild(std::move(result));
        parent.addChild(std::move(group));
        return ptr;
    }

    void setFeedback(std::string_view message, bool error = true) {
        if (feedback) {
            feedback->setText(message);
            feedback->setColor(
                colorSpecFromRole(error ? ColorRole::Error : ColorRole::OnSurfaceVariant));
            feedback->setVisible(!message.empty());
            feedback->setParticipatesInLayout(!message.empty());
            if (!message.empty() && scroll && !setupOpen() && mode != "settings")
                scroll->requestScrollIntoView(feedback);
        }
    }

    void detach(Node *child, Node &parent) {
        if (!child)
            return;
        if (dispatcher)
            for (Node *node = dispatcher->focusedArea(); node; node = node->parent())
                if (node == child) {
                    dispatcher->setFocus(nullptr);
                    break;
                }
        forgetMetrics(child);
        child->setVisible(false);
        retired.push_back(parent.removeChild(child));
    }

    void stopOpening() {
        if (openingAnimation && owner.animationManager())
            owner.animationManager()->cancel(openingAnimation);
        openingAnimation = 0;
        if (openingPanel)
            openingPanel->setOpacity(1.f);
        openingPanel = nullptr;
    }

    void showOverlay() {
        owner.setVisible(true);
        owner.setHitTestVisible(true);
        owner.setExcludeSubtreeFromTabOrder(false);
        stopOpening();
        auto *target = confirmation.empty() ? panel : confirmPanel;
        auto *animations = owner.animationManager();
        if (target && animations && !model.settings.reducedMotion &&
            model.settings.fx != FxLevel::Off) {
            openingPanel = target;
            target->setOpacity(.6f);
            openingAnimation = animations->animate(
                .6f, 1.f, 150.f, Easing::EaseOutCubic,
                [target](float opacity) { target->setOpacity(opacity); }, {}, target);
        }
    }

    void focusFirst() {
        if (!dispatcher)
            return;
        if (!confirmation.empty()) {
            dispatcher->setFocus(confirmCancel->inputArea());
            return;
        }
        auto *target = dispatcher->firstTabFocusUnder(page ? static_cast<Node *>(page) : panel);
        if (!target)
            target = dispatcher->firstTabFocusUnder(panel);
        dispatcher->setFocus(target);
        if (scroll && target)
            scroll->requestScrollIntoView(target);
        if (!dispatcher->focusedArea())
            dispatcher->setFocus(blocker);
    }

    std::size_t selectedTreeIndex() const {
        for (std::size_t i = 0; i < treeEntries.size(); ++i)
            if (treeEntries[i].category == tab && treeEntries[i].section == selectedSection)
                return i;
        return 0;
    }

    void applyLocation() {
        for (std::size_t i = 0; i < categoryPages.size(); ++i)
            if (auto *body = categoryPages[i]) {
                const bool active = i == std::size_t(tab);
                body->setVisible(active);
                body->setParticipatesInLayout(active);
                body->setExcludeSubtreeFromTabOrder(!active);
            }
        for (const auto &section : sections) {
            const bool shown = selectedSection.empty() || section.id == selectedSection;
            section.node->setVisible(shown);
            section.node->setParticipatesInLayout(shown);
            section.node->setExcludeSubtreeFromTabOrder(!shown);
        }
        for (const auto &entry : treeEntries) {
            const bool root = entry.section.empty();
            const bool shown = root || expanded[std::size_t(entry.category)];
            entry.button->setVisible(shown);
            entry.button->setParticipatesInLayout(shown);
            entry.button->setSelected(entry.category == tab && entry.section == selectedSection);
            if (root)
                entry.button->setText(
                    std::string(expanded[std::size_t(entry.category)] ? "▾ " : "▸ ") +
                    tabNames[std::size_t(entry.category)]);
        }
        for (std::size_t i = 0; i < compactEntries.size(); ++i)
            if (compactEntries[i].first == tab && compactEntries[i].second == selectedSection)
                categoryPicker->setSelectedIndexSilently(i);
        detailTitle->setText(std::string(tabNames[std::size_t(tab)]) +
                             (selectedSection.empty() ? "" : " / " + currentLocationTitle()));
        updateSettingsHeader();
        if (categoryNavigation) {
            if (categoryNavigation->focusArea()->focused())
                categoryNavigation->controller().onFocusGain();
            else if (!treeEntries.empty())
                navigation->requestScrollIntoView(treeEntries[selectedTreeIndex()].button);
        }
    }

    std::string currentLocationTitle() const {
        for (const auto &section : sections)
            if (section.id == selectedSection)
                return section.title;
        return {};
    }

    void updateSettingsHeader() {
        if (!detailTitle)
            return;
        const bool showTitle = !searchingSettings && navigation->visible();
        detailTitle->setVisible(showTitle);
        detailTitle->setParticipatesInLayout(showTitle);
        std::string_view scope, prefix;
        if (tab == Tab::Servers && displayedServer && serverIndex < model.servers.size() &&
            model.servers[serverIndex].name == *displayedServer) {
            scope = networkCaption(model.servers[serverIndex]);
            prefix = "Editing network: ";
        } else if (tab == Tab::Identities && identityIndex < model.identities.size()) {
            scope = model.identities[identityIndex].name;
            prefix = "Editing identity: ";
        }
        const bool showingScope = !searchingSettings && !selectedSection.empty() && !scope.empty();
        if (showingScope && (!settingsScope->text().starts_with(prefix) ||
                             settingsScope->text().substr(prefix.size()) != scope))
            settingsScope->setText(std::string(prefix) + std::string(scope));
        settingsScope->setVisible(showingScope);
        settingsScope->setParticipatesInLayout(showingScope);
    }

    void chooseLocation(Tab next, std::string section = {}) {
        clearSettingsSearch();
        if (tab != next || selectedSection != section)
            stopRecording(false);
        const bool enteringChat = tab != Tab::Chat && next == Tab::Chat;
        tab = next;
        selectedSection = std::move(section);
        if (!selectedSection.empty())
            expanded[std::size_t(tab)] = true;
        if (enteringChat && foolEditor.list) {
            const auto scope = foolEditor.network->selectedIndex();
            refreshFoolNetworks(scope < foolEditor.scopes.size() ? foolEditor.scopes[scope] : "");
            refreshFoolRuleList();
        }
        applyLocation();
        scroll->setScrollOffset(0);
    }

    void chooseTab(Tab next) { chooseLocation(next); }

    void rebuildTree() {
        if (!categoryNavigation)
            return;
        categoryNavigation->clearItems();
        for (const auto &entry : treeEntries)
            detach(entry.button, *categoryNavigation);
        treeEntries.clear();
        compactEntries.clear();
        std::vector<std::string> captions;
        static constexpr const char *icons[] = {"palette",  "keyboard", "messages", "sparkles",
                                                "volume-2", "network",  "user",     "database"};
        for (std::size_t i = 0; i < std::size(tabNames); ++i) {
            const auto category = Tab(i);
            compactEntries.emplace_back(category, "");
            captions.emplace_back(tabNames[i]);
            const auto add = [this, category](std::string id, std::string title) {
                auto *choice = button(
                    *categoryNavigation, title,
                    [this, category, id] {
                        if (id.empty()) {
                            auto &open = expanded[std::size_t(category)];
                            open = tab != category || !selectedSection.empty() || !open;
                        }
                        chooseLocation(category, id);
                        if (dispatcher)
                            dispatcher->setFocus(categoryNavigation->focusArea());
                    },
                    ButtonVariant::Ghost);
                choice->setFillWidth(true);
                choice->setContentAlign(ButtonContentAlign::Start);
                choice->inputArea()->setTabFocusKey(id.empty()
                                                        ? "blastirc.settings.category." +
                                                              std::to_string(std::size_t(category))
                                                        : "blastirc.settings.section." + id);
                categoryNavigation->registerItem(
                    choice, [this, category, id] { chooseLocation(category, id); });
                treeEntries.push_back({category, std::move(id), choice});
                return choice;
            };
            auto *root = add("", tabNames[i]);
            root->setTooltip(tabNames[i]);
            root->setGlyph(icons[i]);
            root->label()->setFontWeight(FontWeight::Bold);
            for (auto &metric : metrics)
                if (metric.node == root)
                    metric.explicitBold = true;
            for (const auto &section : sections)
                if (section.category == category) {
                    auto *leaf = add(section.id, "  " + section.title);
                    leaf->setTooltip(section.title);
                    compactEntries.emplace_back(category, section.id);
                    captions.push_back(std::string(tabNames[i]) + " / " + section.title);
                }
        }
        categoryPicker->setOptions(std::move(captions));
        if (!selectedSection.empty() &&
            std::none_of(sections.begin(), sections.end(), [this](const auto &section) {
                return section.category == tab && section.id == selectedSection;
            }))
            selectedSection.clear();
        applyLocation();
    }

    std::string_view appliedBinding(const std::string &name) const {
        const auto &bindings = model.settings.bindings;
        const auto configured = bindings.find(name);
        return configured == bindings.end() ? bindingCommands().at(name).defaultChord
                                            : std::string_view(configured->second);
    }

    void restoreBindingField(Input &field, const std::string &name) {
        const auto applied = appliedBinding(name);
        if (field.value() != applied)
            field.setValue(applied);
        field.setInvalid(false);
    }

    static void showBindingWarning(Label &warning, std::string_view text) {
        warning.setText(text);
        warning.setVisible(!text.empty());
        warning.setParticipatesInLayout(!text.empty());
    }

    void changeBinding(const std::string &name, std::string_view candidate, bool editing = false) {
        const auto &[field, warning] = bindingControls.at(name);
        auto &bindings = model.settings.bindings;
        const auto conflict = ui_logic::bindingConflict(bindings, name, candidate);
        if (conflict.empty()) {
            if (!editing)
                bindings.insert_or_assign(name, candidate);
            showBindingWarning(*warning, "");
        } else {
            showBindingWarning(*warning, "Shortcut not applied: conflicts with " +
                                             std::string(commandDisplayName(conflict)) + ".");
            if (scroll)
                scroll->requestScrollIntoView(field->parent()->parent());
        }
        if (editing)
            field->setInvalid(!conflict.empty());
        else
            restoreBindingField(*field, name);
    }

    void stopRecording(bool commit) {
        auto *control = std::exchange(recordingButton, nullptr);
        if (!control)
            return;
        control->inputArea()->setCapturesAllKeys(false);
        control->setText("Record");
        control->setVariant(ButtonVariant::Default);
        if (commit && !recordedStrokes.empty())
            changeBinding(recordingName, recordedStrokes);
        else
            restoreBindingField(*recordingField, recordingName);
        recordingField = nullptr;
        recordingName.clear();
        recordedStrokes.clear();
    }

    void startRecording(Button *control, Input *field, const std::string &name) {
        stopRecording(false);
        recordingButton = control;
        recordingField = field;
        recordingName = name;
        control->setText("Finish");
        control->setVariant(ButtonVariant::Primary);
        control->inputArea()->setCapturesAllKeys(true);
        if (dispatcher)
            dispatcher->setFocus(control->inputArea());
        if (scroll)
            scroll->requestScrollIntoView(control);
    }

    void recordKey(const InputArea::KeyData &key) {
        if (!recordingButton || !key.pressed || key.preedit)
            return;
        const auto modifiers = key.modifiers & (KeyMod::Ctrl | KeyMod::Alt | KeyMod::Super);
        if (modifiers == KeyMod::Ctrl && (key.sym == XKB_KEY_g || key.sym == XKB_KEY_G)) {
            stopRecording(false);
            return;
        }
        if (modifiers == KeyMod::Ctrl &&
            (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_KP_Enter)) {
            stopRecording(true);
            return;
        }
        if (auto stroke = bindingStroke(key); !stroke.empty()) {
            if (!recordedStrokes.empty())
                recordedStrokes += ' ';
            recordedStrokes += stroke;
            recordingField->setValue(recordedStrokes);
        }
    }

    void beginPanel(std::string name, std::string_view title, bool tabs) {
        chatAgentTest.reset();
        chatAgentTestButton = nullptr;
        chatAgentTestStatus = nullptr;
        chatAgentModels.clear();
        stopChatSummaryProgress();
        chatSummaryTopicSubmit = {};
        if (mode == "dcc") {
            dccPicker.cancel();
            dccPicking = false;
            dccFile = {};
            dccCards.clear();
        }
        if (setupOpen() && name != "first-run" && name != "add-connection") {
            setup = {};
            setupFromSettings = false;
        }
        if (name != "settings" && !setupFromSettings)
            pendingAddresses.clear();
        if (mode == "whois" && name != "whois") {
            model.whoisProfile.open = false;
            model.whoisProfile.loading = false;
            ++model.whoisProfile.revision;
        }
        if (mode == "channel-tools" && name != "channel-tools")
            model.channelTools.open = false;
        if (mode == "channel-directory" && name != "channel-directory" &&
            model.channelDirectory.request == directoryRendered.request)
            model.channelDirectory.open = false;
        toolsIdentity = toolsStatus = modesStatus = nullptr;
        requestOperator = nullptr;
        modeToggles.fill(nullptr);
        profileCards.clear();
        profileLoading = profileError = nullptr;
        if (mode.empty() && confirmation.empty() && dispatcher)
            returnFocus = dispatcher->captureTabFocus();
        hideConfirmation();
        stopRecording(false);
        stopOpening();
        detach(panel, owner);
        panel = nullptr;
        page = nullptr;
        categoryNavigation = nullptr;
        navigation = nullptr;
        categoryPicker = nullptr;
        detailTitle = settingsScope = nullptr;
        settingsSearch = nullptr;
        settingsResults = nullptr;
        resultsHeading = resultsHint = nullptr;
        resultRows.clear();
        rankedTargets.clear();
        searchingSettings = false;
        searchTargets.clear();
        categoryPages.fill(nullptr);
        bindingControls.clear();
        bindingConflicts = nullptr;
        topicTitle = nullptr;
        sections.clear();
        treeEntries.clear();
        compactEntries.clear();
        selectedSection.clear();
        feedback = themeStatus = backgroundBlurStatus = applicationStatus = motionStatus =
            soundStatus = cursorStatus = identityScope = connectionStatus = nullptr;
        connectButton = saveButton = nullptr;
        certificateReview = nullptr;
        certificatePort = nullptr;
        certificateTrust = nullptr;
        certificateFingerprint = nullptr;
        setupConnect = nullptr;
        moderationReview = nullptr;
        saveFeedbackActive = false;
        networkPicker = identityPicker = nullptr;
        invalidFields.clear();
        mode = std::move(name);
        auto background = std::make_unique<Box>();
        panel = background.get();
        panel->setDialogStyle();
        track(panel, MetricKind::Panel);
        panel->setClipChildren(true);
        panel->setZIndex(2);
        auto layout = column(tabs ? 8 : 10);
        chrome = layout.get();
        padding(*chrome, tabs ? 12 : 18);
        auto *header = row(*chrome, false);
        auto *heading = label(*header, title, true);
        heading->setFlexGrow(tabs ? 0.f : 1.f);
        if (mode == "chat-summary")
            chatSummaryClose = button(*header, "Cancel", [this] { dismiss(); }, ButtonVariant::Ghost);
        else if (!tabs && mode != "chat-summary-topic")
            button(*header, "Close", [this] { dismiss(); }, ButtonVariant::Ghost);
        if (tabs) {
            settingsSearch = text(*chrome, "Search settings", {},
                                  [this](const std::string &) { filterSettings(); });
            settingsSearch->setPlaceholder("Try zoom, fonts, or cursor blink");
            settingsSearch->setOnFocusGain([this] { stopRecording(false); });
            settingsSearch->inputArea()->setTabFocusKey("blastirc.settings.search");
            settingsSearch->setOnKeyEvent([this](std::uint32_t sym, std::uint32_t mods) {
                return moveSettingsResult(sym, mods);
            });
            settingsSearch->setOnSubmit(
                [this](const std::string &) { jumpToSetting(selectedResult); });
        }
        auto viewport = std::make_unique<ScrollView>();
        scroll = viewport.get();
        track(scroll, MetricKind::Scroll);
        scroll->setFlexGrow(1);
        scroll->setFillWidth(true);
        scroll->setFillHeight(true);
        scroll->setReserveScrollbarGutter(true);
        scroll->setViewportPaddingH(0);
        scroll->setViewportPaddingV(0);
        scroll->content()->setDirection(FlexDirection::Vertical);
        scroll->content()->setAlign(FlexAlign::Stretch);
        scroll->content()->setGap(10);
        track(scroll->content(), MetricKind::Flex);
        if (tabs) {
            auto compact = std::make_unique<Select>();
            categoryPicker = compact.get();
            std::vector<std::string> names(std::begin(tabNames), std::end(tabNames));
            compact->setOptions(std::move(names));
            if (dispatcher)
                if (auto *area = dispatcher->firstTabFocusUnder(compact.get()))
                    area->setTabFocusKey("blastirc.settings.location");
            compact->setSelectedIndexSilently(std::size_t(tab));
            compact->setOnSelectionChanged([this](std::size_t index, std::string_view) {
                if (index < compactEntries.size())
                    chooseLocation(compactEntries[index].first, compactEntries[index].second);
            });
            compact->setNotifyOnReselect(true);
            compact->setFillWidth(true);
            compact->setFlexGrow(1.f);
            compact->setVisible(false);
            track(compact.get(), MetricKind::Select);
            header->addChild(std::move(compact));

            auto body = column(8);
            body->setDirection(FlexDirection::Horizontal);
            body->setFillHeight(true);
            body->setFlexGrow(1);
            auto sidebar = std::make_unique<ScrollView>();
            navigation = sidebar.get();
            sidebar->setFillHeight(true);
            sidebar->setViewportPaddingH(0);
            sidebar->setViewportPaddingV(0);
            sidebar->setReserveScrollbarGutter(true);
            sidebar->setFill(colorSpecFromRole(ColorRole::Surface));
            track(sidebar.get(), MetricKind::Scroll);
            sidebar->content()->setDirection(FlexDirection::Vertical);
            sidebar->content()->setAlign(FlexAlign::Stretch);
            auto nav = std::make_unique<RovingListNavHost>(RovingListNavController::Options{
                .axis = RovingListNavAxis::Vertical,
                .mode = RovingListNavMode::FollowFocus,
                .keepItemsInTabOrder = false,
                .scrollIntoView =
                    [this](const Node *target) {
                        if (navigation)
                            navigation->requestScrollIntoView(target);
                    },
                .syncIndexFromSelection = [this] { return selectedTreeIndex(); },
            });
            categoryNavigation = nav.get();
            nav->setTabFocusKey("blastirc.settings.categories");
            nav->setFillWidth(true);
            nav->setGap(2);
            nav->setPadding(6);
            track(nav.get(), MetricKind::Flex);
            nav->focusArea()->setOnKeyDown([this](const InputArea::KeyData &key) {
                if (!key.pressed || key.preedit)
                    return;
                if (const int step = emacsListStep(key.sym, key.modifiers)) {
                    categoryNavigation->controller().handleKey(step < 0 ? XKB_KEY_Up : XKB_KEY_Down,
                                                               0);
                    return;
                }
                if (key.modifiers)
                    return;
                if (key.sym == XKB_KEY_Left) {
                    if (!selectedSection.empty())
                        chooseLocation(tab);
                    else {
                        expanded[std::size_t(tab)] = false;
                        applyLocation();
                    }
                } else if (key.sym == XKB_KEY_Right) {
                    if (selectedSection.empty()) {
                        if (!expanded[std::size_t(tab)]) {
                            expanded[std::size_t(tab)] = true;
                            applyLocation();
                        } else {
                            for (const auto &section : sections)
                                if (section.category == tab) {
                                    chooseLocation(tab, section.id);
                                    break;
                                }
                        }
                    }
                } else if ((key.sym == XKB_KEY_Return || key.sym == XKB_KEY_KP_Enter ||
                            key.sym == XKB_KEY_space) &&
                           selectedSection.empty()) {
                    expanded[std::size_t(tab)] = !expanded[std::size_t(tab)];
                    applyLocation();
                } else {
                    categoryNavigation->controller().handleKey(key.sym, key.modifiers);
                }
            });
            sidebar->content()->addChild(std::move(nav));
            body->addChild(std::move(sidebar));
            auto detail = column(8);
            detail->setFillHeight(true);
            detail->setFlexGrow(1);
            detail->setMinWidth(0);
            detailTitle = label(*detail, "", true);
            settingsScope = label(*detail, "");
            settingsScope->setMaxLines(1);
            detail->addChild(std::move(viewport));
            auto results = std::make_unique<ScrollView>();
            settingsResults = results.get();
            track(settingsResults, MetricKind::Scroll);
            results->setFlexGrow(1);
            results->setFillWidth(true);
            results->setFillHeight(true);
            results->setReserveScrollbarGutter(true);
            results->setViewportPaddingH(0);
            results->setViewportPaddingV(0);
            results->content()->setDirection(FlexDirection::Vertical);
            results->content()->setAlign(FlexAlign::Stretch);
            results->content()->setGap(2);
            track(results->content(), MetricKind::Flex);
            resultsHeading = label(*results->content(), "", true);
            resultsHint = label(*results->content(), "");
            detail->addChild(std::move(results));
            body->addChild(std::move(detail));
            chrome->addChild(std::move(body));
        } else {
            chrome->addChild(std::move(viewport));
        }
        feedback = label(tabs || setupOpen() ? *chrome : *scroll->content(), "");
        feedback->setColor(colorSpecFromRole(ColorRole::Error));
        feedback->setVisible(false);
        feedback->setParticipatesInLayout(false);
        auto *footer = row(*chrome, !tabs);
        if (mode == "whois" || mode == "channel-tools" || mode == "channel-directory" || mode == "dcc") {
            footer->setVisible(false);
            footer->setParticipatesInLayout(false);
            footer->setExcludeSubtreeFromTabOrder(true);
        }
        if (tabs) {
            auto *persistence =
                label(*footer, "Valid changes apply immediately.\nAutosave every 30s and on exit.");
            persistence->setFlexGrow(1);
            persistence->setColor(colorSpecFromRole(ColorRole::OnSurfaceVariant));
            persistence->setTooltip(
                "Changes take effect immediately, except server addresses awaiting credential "
                "reuse approval. Automatic saving is attempted every 30 seconds and on exit; "
                "invalid profiles or storage errors prevent a write. Save now requests an earlier "
                "write. Close keeps applied changes and discards unconfirmed addresses.");
            saveButton =
                button(*footer, "Save now", [this] { saveSettings(); }, ButtonVariant::Primary);
            footer->setJustify(FlexJustify::End);
            button(*footer, "Close", [this] { dismiss(); });
        } else if (setupOpen()) {
            setupConnect = button(
                *footer, "Save and connect", [this] { submitSetup(false); },
                ButtonVariant::Primary);
            if (mode == "first-run")
                saveButton = button(*footer, "Continue offline", [this] { submitSetup(true); });
            else
                button(*footer, "Cancel", [this] { dismiss(); });
        } else if (mode == "sidebar-category") {
            button(*footer, renamingCategory ? "Rename" : "Create",
                   [this] { submitSidebarCategory(); }, ButtonVariant::Primary);
            button(*footer, "Cancel", [this] { dismiss(); });
        } else if (mode == "chat-summary-topic") {
            button(*footer, "Cancel", [this] { dismiss(); });
            button(*footer, "Summarize", [this] { submitChatSummaryTopic(); },
                   ButtonVariant::Primary);
        } else if (mode == "chat-summary") {
            chatSummaryFooter = footer;
            footer->setJustify(FlexJustify::End);
            setSummaryVisible(*footer, false);
            chatSummaryCopied = label(*footer, "");
            chatSummaryCopied->setFlexGrow(1.f);
            chatSummarySelect = button(*footer, "Select all", [this] {
                if (dispatcher)
                    dispatcher->setFocus(chatSummaryResult->inputArea());
                chatSummaryResult->selectAll();
            });
            chatSummaryCopy = button(
                *footer, "Copy Markdown",
                [this] {
                    if (auto *clipboard = Input::textClipboard()) {
                        clipboard->setClipboardText(chatSummaryStage == ChatSummaryStage::Failed
                                                        ? chatSummaryResult->value()
                                                        : chatSummaryMarkdown);
                        chatSummaryCopied->setText("Copied");
                    }
                },
                ButtonVariant::Primary);
        } else if (mode == "search") {
            button(*footer, "Find", [this] { search(); }, ButtonVariant::Primary);
            button(*footer, "Cancel", [this] { dismiss(); });
        } else if (mode == "global-search" || mode == "activity-filter") {
            button(*footer, mode == "global-search" ? "Find" : "Apply filters",
                   [this] { submitCollection(); }, ButtonVariant::Primary);
            button(*footer, "Cancel", [this] { dismiss(); });
        } else if (mode == "topic") {
            auto *update =
                button(*footer, "Update topic", [this] { updateTopic(); }, ButtonVariant::Primary);
            const auto buffer = model.buffers.find(topicBuffer);
            update->setEnabled(buffer != model.buffers.end() && buffer->second.kind == "channel" &&
                               buffer->second.joined);
            button(*footer, "Cancel", [this] { dismiss(); });
        } else if (mode == "moderation") {
            moderationReview = button(
                *footer, "Review action", [this] { reviewModeration(); },
                ButtonVariant::Destructive);
            button(*footer, "Cancel", [this] { dismiss(); });
        } else if (mode == "nick-color") {
            button(
                *footer, "Save color",
                [this] {
                    if (!invalidFields.empty()) {
                        setFeedback("Use #RRGGBB, or leave the field empty to use the palette.");
                        return;
                    }
                    save({}, true);
                },
                ButtonVariant::Primary);
            button(*footer, "Use palette color", [this] {
                if (pendingSaveRequest)
                    return;
                model.settings.nickColors.erase(nick);
                save({}, true);
            });
        } else if (mode != "whois" && mode != "channel-tools" && mode != "channel-directory" &&
                   mode != "status-details" && mode != "chat-summary" && mode != "dcc") {
            button(*footer, "OK", [this] { dismiss(); }, ButtonVariant::Primary);
        }
        panel->addChild(std::move(layout));
        owner.addChild(std::move(background));
        showOverlay();
    }

    void buildSettingsCategory() {
        currentSection.clear();
        currentSectionId.clear();
        addSettingsTarget(tab, tabNames[std::size_t(tab)], "", "", page, "page");
        indexingSettings = true;
        switch (tab) {
        case Tab::Appearance:
            appearance();
            break;
        case Tab::Keys:
            keys();
            break;
        case Tab::Chat:
            chat();
            break;
        case Tab::Fx:
            effects();
            break;
        case Tab::Sounds:
            sounds();
            break;
        case Tab::Servers:
            connection();
            break;
        case Tab::Identities:
            identities();
            break;
        case Tab::Data:
            dataStorage();
            break;
        }
        indexingSettings = false;
    }

    void rebuildPage(bool focusContent = true) {
        if (!scroll)
            return;
        stopRecording(false);
        if (mode == "settings" && categoryPages[std::size_t(tab)]) {
            auto *oldPage = categoryPages[std::size_t(tab)];
            const auto inside = [oldPage](const Node *node) {
                for (; node; node = node->parent())
                    if (node == oldPage)
                        return true;
                return false;
            };
            std::erase_if(sections, [&](const auto &section) { return inside(section.node); });
            std::erase_if(searchTargets, [&](const auto &target) { return inside(target.node); });
            std::erase_if(invalidFields, [&](auto *field) { return inside(field); });
            std::erase_if(identityScopes, [&](const auto &scope) { return inside(scope.first); });
            std::erase_if(sharedIdentityFields,
                          [&](const auto &field) { return inside(field.control); });
            if (tab == Tab::Keys)
                bindingControls.clear();
            if (tab == Tab::Servers) {
                networkPicker = networkIdentityPicker = nullptr;
                connectionStatus = sojuStatus = nullptr;
                connectButton = sojuSubmit = nullptr;
                certificateReview = nullptr;
                certificatePort = nullptr;
                certificateTrust = nullptr;
                certificateFingerprint = nullptr;
                displayedServer.reset();
                sojuMutationButtons.clear();
            }
            auto *allPages = page;
            detach(oldPage, *allPages);
            auto replacement = column(16);
            page = replacement.get();
            categoryPages[std::size_t(tab)] = page;
            allPages->addChild(std::move(replacement));
            buildSettingsCategory();
            page = allPages;
            rebuildTree();
            filterSettings();
            updateIdentityScope();
            if (focusContent)
                focusFirst();
            return;
        }
        searchTargets.clear();
        sections.clear();
        categoryPages.fill(nullptr);
        bindingControls.clear();
        bindingConflicts = nullptr;
        detach(page, *scroll->content());
        themeStatus = backgroundBlurStatus = applicationStatus = motionStatus = soundStatus =
            cursorStatus = identityScope = connectionStatus = nullptr;
        connectButton = nullptr;
        certificateReview = nullptr;
        certificatePort = nullptr;
        certificateTrust = nullptr;
        certificateFingerprint = nullptr;
        sojuStatus = nullptr;
        displayedServer.reset();
        sojuMutationButtons.clear();
        sojuSubmit = nullptr;
        topicTitle = nullptr;
        networkPicker = identityPicker = nullptr;
        invalidFields.clear();
        identityScopes.clear();
        sharedIdentityFields.clear();
        networkIdentityPicker = nullptr;
        setFeedback("");
        auto content = column(mode == "settings" ? 16 : 12);
        page = content.get();
        scroll->content()->addChild(std::move(content));
        scroll->setScrollOffset(0);
        if (mode == "settings") {
            lastApplicationStatus.clear();
            const auto selectedTab = tab;
            auto *allPages = page;
            for (std::size_t category = 0; category < categoryPages.size(); ++category) {
                tab = Tab(category);
                auto body = column(16);
                page = body.get();
                categoryPages[category] = page;
                allPages->addChild(std::move(body));
                buildSettingsCategory();
                const bool active = tab == selectedTab;
                page->setVisible(active);
                page->setParticipatesInLayout(active);
                page->setExcludeSubtreeFromTabOrder(!active);
            }
            tab = selectedTab;
            page = allPages;
            rebuildTree();
            filterSettings();
            applicationStatus = label(*page, "");
            applicationStatus->setColor(colorSpecFromRole(ColorRole::Error));
            applicationStatus->setVisible(false);
            applicationStatus->setParticipatesInLayout(false);
        } else if (mode == "status-details") {
            auto *field = profileField(*page, "Feedback", "blastirc.status.details");
            field->setMultiline(true);
            metrics.back().kind = MetricKind::ProfileInput;
            field->setValue(statusSnapshot);
            field->selectAll();
            field->moveCaretLeft();
        } else if (mode == "dcc") {
            buildDcc();
        } else if (mode == "whois") {
            profileLoading = profileField(*page, "Loading", "blastirc.whois.loading");
            profileError = profileField(*page, "Error", "blastirc.whois.error");
            profileError->setTextColors(themeForegroundColor("error"), {}, {}, {});
            const auto &profile = model.whoisProfile;
            pendingPrivateNote.reset();
            if (profile.privateNoteAvailable) {
                label(*page, profile.target + " · " +
                                 std::string(serverDisplayName(model, profile.server)), true);
                privateNote = text(*page, "Private note (only on this device)", profile.privateNote,
                                   {});
                privateNote->setMultiline(true);
                privateNote->inputArea()->setTabFocusKey("blastirc.whois.private-note");
                metrics.back().kind = MetricKind::ProfileInput;
                button(*page, "Save private note", [this] {
                    if (model.whoisProfile.requestId != profileRequest)
                        return;
                    pendingPrivateNote = privateNote->value();
                    model.actions.push_back({"private-note", {}, *pendingPrivateNote, profileRequest});
                });
            }
            privateNoteStatus = profileField(*page, "Private note status", "blastirc.whois.note-status");
            profileValue(*privateNoteStatus, profile.privateNoteError);
            updateProfile();
        } else if (setupOpen()) {
            setupForm();
        } else if (mode == "sidebar-category") {
            auto *name = text(*page, "Category name", categoryName,
                              [this](const std::string &value) { categoryName = value; });
            name->setOnSubmit([this](const std::string &) { submitSidebarCategory(); });
        } else if (mode == "search") {
            auto *query = text(*page, "Search", searchQuery,
                               [this](const std::string &value) { searchQuery = value; });
            query->setOnSubmit([this](const std::string &) { search(); });
            label(*page, "Searches saved messages in this conversation. A server-side search is "
                         "also requested when the network supports it.");
        } else if (mode == "global-search" || mode == "activity-filter") {
            auto &filters = mode == "global-search" ? globalSearchFilters : activityFilters;
            if (mode == "global-search") {
                auto *input = text(*page, "Message text", filters.text,
                                   [&filters](const std::string &value) { filters.text = value; });
                input->setOnSubmit([this](const std::string &) { submitCollection(); });
                label(*page, "Searches saved messages, including closed conversations.");
            } else {
                select(*page, "Activity", {"All activity", "Mentions", "Reactions"}, activityKind,
                       [this](std::size_t, std::string_view value) { activityKind = value; });
            }
            std::vector<std::string> networks{""}, names{"All networks"};
            size_t selected = 0;
            for (const auto &server : model.servers) {
                if (server.name == filters.server)
                    selected = networks.size();
                networks.push_back(server.name);
                names.emplace_back(serverDisplayName(model, server.name));
                if (names.back() != server.name)
                    names.back() += " (" + server.name + ")";
            }
            const auto selection = names[selected];
            select(*page, "Network", std::move(names), selection,
                   [&filters, networks = std::move(networks)](std::size_t index, std::string_view) {
                       filters.server = networks[index];
                   });
            text(*page, "Conversation", filters.target,
                 [&filters](const std::string &value) { filters.target = value; });
            text(*page, mode == "global-search" ? "Sender" : "Sender or reactor", filters.sender,
                 [&filters](const std::string &value) { filters.sender = value; });
        } else if (mode == "nick-color") {
            color(*page, nick);
            label(*page, "The override previews immediately. An empty field uses the selected nick "
                         "palette.");
        } else if (mode == "config-error") {
            label(*page, configMessage.empty()
                             ? "No configuration error has been reported by the application."
                             : configMessage);
            if (!configMessage.empty())
                label(
                    *page,
                    "The application has blocked saving and automatic connections; the original "
                    "files are unchanged. Fix the reported configuration file and restart BlastIRC "
                    "to load it. Changing fields here does not repair or reload that file.");
            if (!recoveryMessage.empty())
                button(*page, "View interrupted-send recovery", [this] { open("recovery"); });
        } else if (mode == "recovery") {
            label(*page, recoveryMessage);
            label(*page, "The core restored unconfirmed text to its conversation draft. Delivery "
                         "is uncertain: inspect the conversation before sending it again. BlastIRC "
                         "does not automatically retry uncertain submissions.");
        } else if (mode == "channel-tools") {
            buildChannelTools();
        } else if (mode == "channel-directory") {
            buildChannelDirectory();
        } else if (mode == "moderation") {
            const auto source = model.buffers.find(moderationBuffer);
            label(
                *page,
                moderationNick + " · " +
                    (source == model.buffers.end() ? "Source unavailable" : source->second.target),
                true);
            if (moderationOperation != "kick")
                text(*page, "Explicit mask", moderationMask,
                     [this](const std::string &value) { moderationMask = value; });
            if (moderationOperation == "kick" || moderationOperation == "kickban")
                text(*page, "Kick reason (optional)", kickReason,
                     [this](const std::string &value) { kickReason = value; });
            label(*page, "Review the exact target and mask before confirming. The server decides "
                         "whether each request is authorized.");
        } else if (mode == "topic") {
            const auto found = model.buffers.find(topicBuffer);
            if (found == model.buffers.end()) {
                label(*page, "This conversation no longer exists.");
            } else {
                const auto &buffer = found->second;
                topicTitle =
                    label(*page,
                          (buffer.kind == "server" ? std::string("Server log") : buffer.target) +
                              " · " + std::string(serverDisplayName(model, buffer.server)),
                          true);
                label(*page, std::to_string(buffer.nicks.size()) + " members · " +
                                 (buffer.joined ? "Joined" : "Not joined"));
                auto *field = text(*page, "Topic", editedTopic,
                                   [this](const std::string &value) { editedTopic = value; });
                const bool editable = buffer.kind == "channel" && buffer.joined;
                field->setEnabled(editable);
                field->setOnSubmit([this](const std::string &) { updateTopic(); });
                label(*page, editable ? "The server checks your permission to change the topic. An "
                                        "empty topic clears it."
                                      : "Join a channel to change its topic.");
            }
        }
        updateIdentityScope();
        lastThemeSource.clear();
        if (focusContent)
            focusFirst();
    }

    std::string_view backgroundBlurHelp() const {
        return model.backgroundBlurSupported
                   ? "Blur only applies with transparency enabled and surface opacity below 100%."
                   : "Background blur is unavailable on this Wayland session. Transparency still works.";
    }

    void appearance() {
        auto *theme = section("appearance.theme", "Theme & size");
        static constexpr const char *sourceIds[] = {"auto", "builtin", "noctalia"};
        static constexpr const char *sourceNames[] = {"Automatic", "Built-in",
                                                      "Noctalia (built-in fallback)"};
        const std::size_t sourceIndex =
            model.settings.themeSource == "noctalia" ? 2
            : model.settings.themeSource == "builtin" || model.settings.themeSource == "built-in"
                ? 1
                : 0;
        select(*theme, "Theme source", {std::begin(sourceNames), std::end(sourceNames)},
               sourceNames[sourceIndex], [this](std::size_t index, std::string_view) {
                   if (index < std::size(sourceIds))
                       model.settings.themeSource = sourceIds[index];
               });
        themeStatus = label(*theme, std::string("Active palette: ") + themeSource());
        label(*theme,
              "Automatic and Noctalia use the local palette when available, fall back "
              "to Built-in when missing, and keep current colors if the palette is invalid.");
        toggle(*theme, "Enable transparency", model.settings.transparency,
               [this](bool value) { model.settings.transparency = value; });
        slider(*theme, "Surface opacity", model.settings.opacity, .2, 1, .01,
               [this](float value) { model.settings.opacity = value; });
        label(*theme,
              "Opacity changes backgrounds, not text; desktop transparency needs a compositor.");
        toggle(*theme, "Blur window background", model.settings.backgroundBlur,
               [this](bool value) { model.settings.backgroundBlur = value; });
        backgroundBlurStatus = label(*theme, backgroundBlurHelp());
        slider(*theme, "Interface scale", model.settings.scale, .7, 2, .01,
               [this](float value) { model.settings.scale = value; });
        slider(*theme, "Message text scale", model.settings.messageScale, .7, 2, .01,
               [this](float value) { model.settings.messageScale = value; });
        label(
            *theme,
            "Interface scale resizes controls; message text scale changes conversation text only.");
        if (!catalogOnly && !fontsLoaded) {
            fonts = installedFonts();
            fontsLoaded = true;
        }
        auto *typography = section("appearance.fonts", "Fonts");
        fontPicker(*typography, "Message font family", "Installed message fonts",
                   model.settings.messageFont, "Inter (default)", true);
        const std::vector<std::string> weights{"300", "400", "500", "600", "700"};
        select(*typography, "Message font weight", weights,
               std::to_string(model.settings.messageFontWeight),
               [this](std::size_t index, std::string_view) {
                   model.settings.messageFontWeight = 300 + static_cast<int>(index) * 100;
               });
        fontPicker(*typography, "UI font family", "Installed UI fonts", model.settings.uiFont,
                   "Geist (default)");
        select(*typography, "UI font weight", weights, std::to_string(model.settings.uiFontWeight),
               [this](std::size_t index, std::string_view) {
                   model.settings.uiFontWeight = 300 + static_cast<int>(index) * 100;
               });
        if (fonts.empty())
            label(*typography, "No installed fonts were found; you can still enter a family name.");
        label(*typography, "Type to find installed fonts and choose one to apply, or press Enter "
                           "for a custom family. An empty field uses Geist for the interface or "
                           "Inter for messages. Closing discards unapplied text.");
        spellingSettings(*section("appearance.spellcheck", "Spelling & prediction"));
        auto *cursor = section("appearance.cursor", "Cursor");
        static constexpr const char *shapeIds[] = {"line", "box", "underline"};
        static constexpr const char *shapeNames[] = {"Line", "Solid box", "Underline"};
        const std::size_t shapeIndex = model.settings.cursorShape == "box"         ? 1
                                       : model.settings.cursorShape == "underline" ? 2
                                                                                   : 0;
        select(*cursor, "Cursor shape", {std::begin(shapeNames), std::end(shapeNames)},
               shapeNames[shapeIndex], [this](std::size_t index, std::string_view) {
                   if (index < std::size(shapeIds))
                       model.settings.cursorShape = shapeIds[index];
               });
        static constexpr const char *blinkIds[] = {"off", "step", "smooth"};
        static constexpr const char *blinkNames[] = {"Off", "Step", "Smooth"};
        const std::size_t blinkIndex = model.settings.cursorBlink == "off"         ? 0
                                       : model.settings.cursorBlink == "smooth" ? 2
                                                                                : 1;
        select(*cursor, "Cursor blink", {std::begin(blinkNames), std::end(blinkNames)},
               blinkNames[blinkIndex], [this](std::size_t index, std::string_view) {
                   if (index < std::size(blinkIds))
                       model.settings.cursorBlink = blinkIds[index];
               });
        toggle(*cursor, "Cursor trail", model.settings.cursorTrail,
               [this](bool value) { model.settings.cursorTrail = value; });
        static constexpr const char *trailNames[] = {
            "Classic", "Motion Blur", "Blaze", "Lightning", "Railgun", "Torpedo", "Pixiedust"};
        static_assert(std::size(trailNames) == cursorTrailStyleIds.size());
        const auto trail = std::ranges::find(cursorTrailStyleIds, model.settings.cursorTrailStyle);
        const auto trailIndex =
            trail == cursorTrailStyleIds.end() ? 0 : trail - cursorTrailStyleIds.begin();
        select(*cursor, "Trail style", {std::begin(trailNames), std::end(trailNames)},
               trailNames[trailIndex], [this](std::size_t index, std::string_view) {
                   if (index < cursorTrailStyleIds.size())
                       model.settings.cursorTrailStyle = cursorTrailStyleIds[index];
               });
        slider(*cursor, "Smooth blink fade (ms)", model.settings.cursorSmoothBlinkMs,
               cursorSmoothBlinkMinMs, cursorSmoothBlinkMaxMs, 25,
               [this](float value) { model.settings.cursorSmoothBlinkMs = int(value); });
        cursorStatus = label(*cursor, "");
        label(*cursor,
              "Step blinks on and off; Smooth uses milliseconds per fade (lower is faster). "
              "Trail follows the caret as you edit or navigate, including typing, deleting, "
              "pasting and undoing edits. "
              "Effects Off or Reduced motion suppresses both without changing the shape.");
        button(*cursor, "Try in conversation", [this] { dismiss(); });
        auto *messages = section("appearance.messages", "Messages");
        static constexpr const char *layoutNames[] = {"Message bubbles", "Traditional IRC",
                                                      "Traditional · two-line"};
        const auto layoutSelect = [&](std::string_view name, MessageLayout &layout) {
            select(*messages, name, {std::begin(layoutNames), std::end(layoutNames)},
                   layoutNames[std::clamp(int(layout), 0, 2)],
                   [&layout](std::size_t index, std::string_view) {
                       if (index < std::size(layoutNames))
                           layout = MessageLayout(index);
                   });
        };
        layoutSelect("Channel message layout", model.settings.channelMessageLayout);
        layoutSelect("Direct message layout", model.settings.directMessageLayout);
        label(*messages, "Conversation menus can override these defaults for individual channels "
                         "and direct messages.");
        slider(*messages, "Message spacing (px)", model.settings.chatAppearance.spacing,
               messageSpacingMin, messageSpacingMax, 1,
               [this](float value) { model.settings.chatAppearance.spacing = std::lround(value); });
        label(*messages, "Zero keeps the default spacing; negative values bring messages closer.");
        toggle(*messages, "Show timestamps", model.settings.timestamps,
               [this](bool value) { model.settings.timestamps = value; });
        select(*messages, "Chat clock", {"24-hour", "12-hour"},
               model.settings.chatAppearance.twelveHour ? "12-hour" : "24-hour",
               [this](std::size_t index, std::string_view) {
                   model.settings.chatAppearance.twelveHour = index == 1;
               });
        toggle(*messages, "Show seconds", model.settings.chatAppearance.seconds,
               [this](bool value) { model.settings.chatAppearance.seconds = value; });
        std::vector<std::string> dateLabels;
        std::size_t dateIndex = 0;
        for (const auto &format : chatDateFormats) {
            if (format.id == model.settings.chatAppearance.dateFormat)
                dateIndex = dateLabels.size();
            dateLabels.emplace_back(format.label);
        }
        select(*messages, "Date divider format", dateLabels, dateLabels[dateIndex],
               [this](std::size_t index, std::string_view) {
                   if (index < std::size(chatDateFormats))
                       model.settings.chatAppearance.dateFormat = chatDateFormats[index].id;
               });
        toggle(*messages, "Show avatars", model.settings.avatars,
               [this](bool value) { model.settings.avatars = value; });
        static constexpr const char *avatarIds[] = {"sprite", "monogram", "initials", "none"};
        static constexpr const char *avatarNames[] = {"Generated picture", "Monogram", "Initials",
                                                      "None"};
        std::size_t avatarIndex = 0;
        for (std::size_t i = 0; i < std::size(avatarIds); ++i)
            if (model.settings.avatarStyle == avatarIds[i])
                avatarIndex = i;
        select(*messages, "Avatar style", {std::begin(avatarNames), std::end(avatarNames)},
               avatarNames[avatarIndex], [this](std::size_t index, std::string_view) {
                   if (index < std::size(avatarIds))
                       model.settings.avatarStyle = avatarIds[index];
               });
        static constexpr const char *paletteIds[] = {"THEME", "CLASSIC", "VIVID"};
        static constexpr const char *paletteNames[] = {"Theme", "Classic", "Vivid"};
        const auto paletteIndex = model.settings.nickPalette == "CLASSIC" ? 1
                                  : model.settings.nickPalette == "VIVID" ? 2
                                                                          : 0;
        select(*messages, "Nick palette", {std::begin(paletteNames), std::end(paletteNames)},
               paletteNames[paletteIndex], [this](std::size_t index, std::string_view) {
                   if (index < std::size(paletteIds))
                       model.settings.nickPalette = paletteIds[index];
               });
        slider(*messages, "Message wrap columns (0 = unlimited)", model.settings.messageWrapColumns,
               0, 1000, 1, [this](float value) { model.settings.messageWrapColumns = int(value); });
        label(*messages,
              "Wrapping fits words to the window without adding newlines to copied text.");
        auto *previews = section("appearance.previews", "Previews");
        static constexpr const char *previewModes[] = {"Off", "Click to load", "Automatic"};
        select(*previews, "Link previews", {std::begin(previewModes), std::end(previewModes)},
               previewModes[std::clamp(int(model.settings.linkPreviews), 0, 2)],
               [this](std::size_t index, std::string_view) {
                   if (index < std::size(previewModes))
                       model.settings.linkPreviews = PreviewMode(index);
               });
        select(*previews, "Image previews", {std::begin(previewModes), std::end(previewModes)},
               previewModes[std::clamp(int(model.settings.imagePreviews), 0, 2)],
               [this](std::size_t index, std::string_view) {
                   if (index < std::size(previewModes))
                       model.settings.imagePreviews = PreviewMode(index);
               });
        select(*previews, "Audio and video previews",
               {std::begin(previewModes), std::end(previewModes)},
               previewModes[std::clamp(int(model.settings.mediaPreviews), 0, 2)],
               [this](std::size_t index, std::string_view) {
                   if (index < std::size(previewModes))
                       model.settings.mediaPreviews = PreviewMode(index);
               });
        integer(*previews, "Preview thumbnail height (64–240 px)", model.settings.previewMaxHeight,
                64, 240, [this](int value) { model.settings.previewMaxHeight = value; });
        integer(*previews, "Media size limit (1–512 MiB)", model.settings.previewMediaMaxMiB, 1,
                512, [this](int value) { model.settings.previewMediaMaxMiB = value; });
        integer(*previews, "Media duration limit (1–7200 seconds)",
                model.settings.previewMediaMaxSeconds, 1, 7200,
                [this](int value) { model.settings.previewMediaMaxSeconds = value; });
        label(*previews, "Click to load sends no request until you choose it; Automatic can "
                         "disclose your IP, each preview type has its own permission, media "
                         "never autoplays, and local-network destinations are blocked by default.");
        toggle(*previews, "Allow local-network preview requests", model.settings.previewAllowLocal,
               [this](bool value) { model.settings.previewAllowLocal = value; });
        label(*previews,
              "Local requests let other people's links contact loopback, private "
              "services and metadata endpoints, potentially exposing private data; "
              "this also applies to Automatic previews, so enable only for trusted links.");
        auto *workspace = section("appearance.navigation", "Navigation");
        label(*workspace,
              "Channel hints stay on the selected server; All conversations reaches every server.");
        static constexpr const char *peopleModes[] = {"Expanded", "Avatars only", "Hidden"};
        select(*workspace, "People for the focused channel",
               {std::begin(peopleModes), std::end(peopleModes)},
               peopleModes[std::clamp(int(model.settings.peopleMode), 0, 2)],
               [this](std::size_t index, std::string_view) {
                   model.settings.peopleMode = SidebarMode(index);
               });
        label(*workspace,
              "Your People preference is kept when the panel temporarily needs to hide.");
        label(*workspace, commandLabel(model, "Channel hints", "jump-channel") + " · " +
                              commandLabel(model, "All conversations", "switch-buffer"));
    }

    void spellingSettings(Flex &parent) {
        auto *status = label(parent, "");
        const auto updateStatus = [this, status](bool unavailable) {
            const auto &language = model.settings.spellcheckLanguage;
            status->setText(
                !model.settings.spellcheck ? "Spelling is disabled."
                : unavailable
                    ? "Dictionary " + language + " is unavailable. Choose an installed dictionary."
                : language == "auto" ? "Auto uses LANG (en_US for C/POSIX). A missing dictionary "
                                       "is reported in the composer."
                : language == Spellcheck::allLanguages
                    ? "Uses all installed local dictionaries. No text is sent over the network."
                    : "Uses the local " + language +
                          " dictionary. No text is sent over the network.");
            status->setColor(colorSpecFromRole(model.settings.spellcheck && unavailable
                                                   ? ColorRole::Error
                                                   : ColorRole::OnSurfaceVariant));
        };
        auto *enabled = toggle(parent, "Check spelling", model.settings.spellcheck, {});
        auto *languagePicker = select(parent, "Spelling language", {}, "", {});
        enabled->setOnChange([this, languagePicker, updateStatus](bool value) {
            model.settings.spellcheck = value;
            updateStatus(languagePicker->selectedText().empty());
        });
        languagePicker->setOnSelectionChanged(
            [this, updateStatus](std::size_t index, std::string_view value) {
                const auto language = index == 0   ? std::string_view{"auto"}
                                      : index == 1 ? Spellcheck::allLanguages
                                                   : value;
                model.settings.spellcheckLanguage = language;
                updateStatus(false);
            });
        const auto refreshLanguages = [this, languagePicker, updateStatus] {
            auto languages = Spellcheck::languages(model.settings.spellcheckDictionaryPaths);
            const auto &saved = model.settings.spellcheckLanguage;
            const auto found = std::find(languages.begin(), languages.end(), saved);
            const auto index = std::size_t(found - languages.begin()) + 2;
            const bool unavailable =
                saved != "auto" && saved != Spellcheck::allLanguages && found == languages.end();
            languages.insert(languages.begin(), {"Auto", "All dictionaries"});
            languagePicker->setOptions(std::move(languages));
            if (unavailable) {
                languagePicker->clearSelection();
                languagePicker->setPlaceholder(saved + " (unavailable)");
            } else {
                const auto selected = saved == "auto"                     ? 0
                                      : saved == Spellcheck::allLanguages ? 1
                                                                          : index;
                languagePicker->setSelectedIndexSilently(selected);
            }
            updateStatus(unavailable);
        };
        if (!catalogOnly)
            refreshLanguages();
        const auto reload = [this, refreshLanguages] {
            ++model.spellcheckDictionaryRevision;
            refreshLanguages();
        };

        toggle(parent, "Predict words", model.settings.wordPrediction,
               [this](bool value) { model.settings.wordPrediction = value; });
        label(parent, "Suggests words and short phrases using English word frequencies and recent "
                      "messages you sent in this chat. All prediction stays on this device.");

        constexpr std::array formats{"Off", "Markdown", "Markdown and $ tokens"};
        select(parent, "Format typed markup", {formats.begin(), formats.end()},
               formats[static_cast<std::size_t>(model.settings.typedFormatting)],
               [this](std::size_t index, std::string_view) {
                   model.settings.typedFormatting = static_cast<TypedFormatting>(index);
               });

        label(parent, "Add an absolute path to a Hunspell folder or to one member of a matching "
                      ".aff/.dic pair. Saved paths are used in order before bundled dictionaries.");
        auto *field = text(parent, "Dictionary path", "", {});
        field->setSubmitOnFocusLoss(false);
        auto *error = label(parent, "");
        error->setColor(colorSpecFromRole(ColorRole::Error));
        const auto showError = [this, field, error](std::string_view message) {
            field->setInvalid(!message.empty());
            error->setText(message);
            error->setVisible(!message.empty());
            error->setParticipatesInLayout(!message.empty());
            if (!message.empty() && scroll)
                scroll->requestScrollIntoView(error);
        };
        showError("");
        field->setOnChange([showError](const std::string &) { showError(""); });

        auto *add = button(parent, "Add dictionary path", {});
        auto *pathsPicker = select(parent, "Saved dictionary paths", {}, "", {});
        pathsPicker->setPlaceholder("No saved dictionary paths");
        auto *actions = row(parent);
        auto *remove = button(*actions, "Remove dictionary path", {});
        button(*actions, "Reload dictionaries", reload);
        const auto updatePaths = [this, pathsPicker, remove](std::size_t index) {
            const auto &paths = model.settings.spellcheckDictionaryPaths;
            pathsPicker->setOptions(paths);
            if (!paths.empty())
                pathsPicker->setSelectedIndexSilently(std::min(index, paths.size() - 1));
            pathsPicker->setEnabled(!paths.empty());
            remove->setEnabled(!paths.empty());
        };
        updatePaths(0);
        const auto addPath = [this, field, showError, updatePaths,
                              reload](const std::string &path) {
            auto &paths = model.settings.spellcheckDictionaryPaths;
            if (!Spellcheck::validDictionaryPath(path))
                showError("Enter an absolute local dictionary path.");
            else if (std::find(paths.begin(), paths.end(), path) != paths.end())
                showError("This dictionary path is already saved.");
            else if (!Spellcheck::hasDictionaryPair(path))
                showError("No matching .aff and .dic files were found at this path.");
            else {
                paths.push_back(path);
                reload();
                updatePaths(paths.size() - 1);
                field->setValue("");
                showError("");
            }
        };
        field->setOnSubmit(addPath);
        add->setOnClick([field, addPath] { addPath(field->value()); });
        remove->setOnClick([this, pathsPicker, updatePaths, reload] {
            auto &paths = model.settings.spellcheckDictionaryPaths;
            const auto index = pathsPicker->selectedIndex();
            if (index < paths.size()) {
                paths.erase(paths.begin() + index);
                reload();
                updatePaths(index);
            }
        });
    }

    void fontPicker(Flex &parent, std::string_view familyLabel, std::string_view installedLabel,
                    std::string &family, std::string_view defaultLabel, bool quickChoices = false) {
        static constexpr auto monoFamily = "JetBrains Mono";
        Button *sans = nullptr, *mono = nullptr;
        if (quickChoices) {
            label(parent, "Message typography")->setColor(colorSpecFromRole(ColorRole::OnSurface));
            auto *choices = row(parent);
            sans = button(*choices, "Sans (Inter)", {});
            mono = button(*choices, "Mono (JetBrains Mono)", {});
        }

        auto *field = text(parent, familyLabel, family, {});
        field->setPlaceholder(defaultLabel);
        field->setSubmitOnFocusLoss(false);
        auto options = std::make_shared<std::vector<std::string>>(fonts);
        auto *picker = select(parent, installedLabel, *options, family, {});
        picker->setNotifyOnReselect(true);
        const auto syncSelection = [picker, options, &family, defaultLabel, sans, mono] {
            const auto found = std::find(options->begin(), options->end(), family);
            if (found != options->end())
                picker->setSelectedIndexSilently(std::size_t(found - options->begin()));
            else {
                picker->clearSelection();
                picker->setPlaceholder(family.empty() ? defaultLabel : std::string_view(family));
            }
            if (sans) {
                sans->setSelected(family.empty() ||
                                  g_ascii_strcasecmp(family.c_str(), "Inter") == 0);
                mono->setSelected(g_ascii_strcasecmp(family.c_str(), monoFamily) == 0);
            }
        };
        syncSelection();
        const auto applyFamily = [field, &family, syncSelection](std::string_view value) {
            family = value;
            field->setValue(family);
            syncSelection();
        };
        picker->setOnSelectionChanged(
            [applyFamily](std::size_t, std::string_view value) { applyFamily(value); });
        if (sans) {
            const auto applyPreset = [this, picker, options, applyFamily](std::string_view value) {
                if (*options != fonts) {
                    *options = fonts;
                    picker->setOptions(*options);
                }
                applyFamily(value);
            };
            sans->setOnClick([applyPreset] { applyPreset(""); });
            mono->setOnClick([applyPreset] { applyPreset(monoFamily); });
        }
        field->setOnSubmit([&family, syncSelection](const std::string &value) {
            family = value;
            syncSelection();
        });
        field->setOnChange([this, picker, options, syncSelection](const std::string &query) {
            options->clear();
            for (const auto &font : fonts)
                if (ui_logic::fuzzy(query, font) > -100000)
                    options->push_back(font);
            std::stable_sort(options->begin(), options->end(),
                             [&query](const auto &a, const auto &b) {
                                 return ui_logic::fuzzy(query, a) > ui_logic::fuzzy(query, b);
                             });
            picker->setOptions(*options);
            syncSelection();
        });
    }

    void keys() {
        static constexpr std::array groups{
            "Messaging",      "Cursor movement", "Editing and selection", "Navigation",
            "Other commands", "Formatting",      "IRC commands"};
        static constexpr std::array ids{
            "keyboard.messaging", "keyboard.cursor",     "keyboard.editing", "keyboard.navigation",
            "keyboard.other",     "keyboard.formatting", "keyboard.irc"};
        bindingConflicts = label(*page, "");
        bindingConflicts->setColor(colorSpecFromRole(ColorRole::Error));
        showBindingWarning(*bindingConflicts, "");
        lastConflictBindings.clear();
        for (int category = 0; category < int(std::size(groups)); ++category) {
            Flex *tasks = nullptr;
            for (const auto &[name, command] : bindingCommands()) {
                if (static_cast<int>(command.group) != category)
                    continue;
                if (!tasks) {
                    tasks = section(ids[category], groups[category]);
                    label(*tasks, "Action · Shortcut · Default · Record / Reset", true);
                }
                auto group = std::make_unique<BindingRow>();
                group->setDirection(FlexDirection::Vertical);
                group->setAlign(FlexAlign::Stretch);
                group->setFillWidth(true);
                group->setGap(8);
                track(group.get(), MetricKind::Flex);
                auto *field = text(
                    *group, command.label, appliedBinding(name),
                    [this, name](const std::string &value) { changeBinding(name, value, true); },
                    false, "binding:" + name);
                auto *fieldGroup = dynamic_cast<Flex *>(field->parent());
                fieldGroup->setFillWidth(false);
                fieldGroup->setMinWidth(200);
                fieldGroup->setMaxWidth(320);
                for (auto &metric : metrics)
                    if (metric.node == fieldGroup) {
                        metric.minWidth = 200;
                        metric.maxWidth = 320;
                    }
                fieldGroup->setFlexGrow(1);
                auto *warning = label(*fieldGroup, "");
                warning->setColor(colorSpecFromRole(ColorRole::Error));
                showBindingWarning(*warning, "");
                bindingControls.emplace(name, BindingControls{field, warning});
                field->setSubmitOnFocusLoss(true);
                field->setOnSubmit([this, field, name](const std::string &value) {
                    if (value != appliedBinding(name))
                        changeBinding(name, value);
                    else
                        field->setInvalid(false);
                });
                searchTargets.back().aliases += " " + name;
                field->inputArea()->setTabFocusKey("blastirc.settings.binding." + name);
                field->inputArea()->setTooltip(
                    "Current binding for " + name +
                    ". Enter or leave the field to apply. Space separates strokes; "
                    "C = Control, M = Alt, S = Shift, Super = Windows key. "
                    "RET, TAB, SPC and BACKSPACE name special keys.");
                auto *actions = row(*group, false);
                actions->setFillWidth(false);
                actions->setMinWidth(230);
                for (auto &metric : metrics)
                    if (metric.node == actions)
                        metric.minWidth = 230;
                actions->setFlexGrow(1);
                const std::string defaultChord(command.defaultChord);
                auto *secondary =
                    label(*actions, "Default: " + (defaultChord.empty() ? std::string("Unbound")
                                                                        : defaultChord));
                secondary->setColor(colorSpecFromRole(ColorRole::OnSurfaceVariant));
                secondary->setFlexGrow(1);
                auto *record = button(*actions, "Record", {});
                record->inputArea()->setTabFocusKey("blastirc.settings.record." + name);
                record->setTooltip("Record key sequence, including Tab and Escape. Click Finish "
                                   "or Ctrl+Enter to apply; Ctrl+G cancels.");
                record->inputArea()->setRetainsFocusOnPointerRelease(true);
                record->setOnClick([this, record, field, name] {
                    if (recordingButton == record)
                        stopRecording(true);
                    else
                        startRecording(record, field, name);
                });
                record->inputArea()->setOnKeyDown([this, record, field, name](const auto &key) {
                    if (recordingButton == record)
                        recordKey(key);
                    else if (key.pressed && KeybindMatcher::matches(KeybindAction::Validate,
                                                                    key.sym, key.modifiers))
                        startRecording(record, field, name);
                });
                auto *reset = button(*actions, "Reset", [this, name, defaultChord] {
                    stopRecording(false);
                    changeBinding(name, defaultChord);
                });
                reset->inputArea()->setTabFocusKey("blastirc.settings.reset." + name);
                tasks->addChild(std::move(group));
            }
            if (category == 0 && tasks)
                label(*tasks, "Record captures Tab and Escape; Finish or Ctrl+Enter applies "
                              "the sequence, Ctrl+G cancels, and Shift+Tab moves between "
                              "controls when not recording.");
            if (category == 2 && tasks)
                label(*tasks, "Cycle spelling suggestions replaces the misspelled word at the "
                              "composer caret. Repeat the shortcut to try the next suggestion.");
            if (category == static_cast<int>(BindingGroup::Irc) && tasks)
                label(*tasks,
                      "IRC shortcuts fill the composer without sending. Add any "
                      "arguments and press Send when ready. Undo restores the previous draft.");
        }
        button(*page, "Restore default keymap", [this] {
            stopRecording(false);
            model.settings.bindings = defaultBindings();
            for (const auto &[name, controls] : bindingControls) {
                restoreBindingField(*controls.field, name);
                showBindingWarning(*controls.warning, "");
            }
        });
    }

    void effects() {
        auto *motion = section("effects.general", "General");
        const char *levels[] = {"Off", "Subtle", "Full"};
        select(*motion, "Effects", {"Off", "Subtle", "Full"},
               levels[std::clamp(int(model.settings.fx), 0, 2)],
               [this](std::size_t index, std::string_view) { model.settings.fx = FxLevel(index); });
        toggle(*motion, "Reduced motion", model.settings.reducedMotion,
               [this](bool value) { model.settings.reducedMotion = value; });
        motionStatus = label(*motion, "");
        label(*motion, "Effects Off pauses motion and sound; Reduced motion pauses animations "
                       "only, and both keep your saved preferences.");
        auto *sending = section("effects.sending", "Sending");
        static constexpr const char *movements[] = {"None", "Composer handoff", "Rise", "Pop",
                                                    "Slide"};
        select(
            *sending, "Sending motion", {std::begin(movements), std::end(movements)},
            movements[std::clamp(int(model.settings.sendMotion), 0, int(std::size(movements)) - 1)],
            [this](std::size_t index, std::string_view) {
                if (index < std::size(movements))
                    model.settings.sendMotion = SendMotion(index);
            });
        static constexpr const char *reveals[] = {"None", "Fade"};
        select(*sending, "Sending accent", {std::begin(reveals), std::end(reveals)},
               reveals[std::clamp(int(model.settings.sendReveal), 0, int(std::size(reveals)) - 1)],
               [this](std::size_t index, std::string_view) {
                   if (index < std::size(reveals))
                       model.settings.sendReveal = SendReveal(index);
               });
        label(*sending, "Sent text is readable immediately as the message settles. Composer "
                        "handoff leans in from below; Rise lifts, Pop grows, and Slide moves "
                        "sideways. The optional Fade briefly tints the message background.");
        auto *incoming = section("effects.receiving", "Receiving");
        static constexpr SendMotion incomingValues[] = {
            SendMotion::None, SendMotion::Rise, SendMotion::Pop, SendMotion::Slide,
            SendMotion::IonBreach};
        static constexpr const char *incomingNames[] = {
            "None", "Rise · upward", "Pop · short zoom", "Slide · from the side", "Ion Breach"};
        std::size_t incomingIndex = 0;
        for (std::size_t i = 0; i < std::size(incomingValues); ++i)
            if (model.settings.incomingMotion == incomingValues[i])
                incomingIndex = i;
        select(*incoming, "Incoming movement", {std::begin(incomingNames), std::end(incomingNames)},
               incomingNames[incomingIndex], [this](std::size_t index, std::string_view) {
                   if (index < std::size(incomingValues))
                       model.settings.incomingMotion = incomingValues[index];
               });
        static constexpr const char *incomingReveals[] = {"None", "Fade · opacity"};
        select(*incoming, "Incoming reveal",
               {std::begin(incomingReveals), std::end(incomingReveals)},
               incomingReveals[std::clamp(int(model.settings.incomingReveal), 0,
                                          int(std::size(incomingReveals)) - 1)],
               [this](std::size_t index, std::string_view) {
                   if (index < std::size(incomingReveals))
                       model.settings.incomingReveal = SendReveal(index);
               });
        slider(*incoming, "Incoming duration (100–2000 ms)", model.settings.incomingDurationMs, 100,
               2000, 10, [this](float value) { model.settings.incomingDurationMs = value; });
        label(*incoming, "Ion Breach sends a wave of light behind stationary text. Full adds a "
                         "second wave and a violet wake. Fade works with or without movement.");
        label(*incoming, "Incoming movement and reveal apply only to new live messages, never "
                         "restored history or fools.");
        auto *physics = section("effects.physics", "Physics");
        auto *gravity = slider(*physics, "Gravity", model.settings.gravity, -200, 500, 1,
                               [this](float value) { model.settings.gravity = value; });
        auto *drag = slider(*physics, "Particle drag", model.settings.drag, 0, 10, .01,
                            [this](float value) { model.settings.drag = value; });
        auto *shake = slider(*physics, "Overlay shake", model.settings.shake, 0, 3, .01,
                             [this](float value) { model.settings.shake = value; });
        label(*physics,
              "Gravity pulls particles, drag slows them, and shake moves event overlays.");
        button(*physics, "Reset physics", [this, gravity, drag, shake] {
            model.settings.gravity = 80;
            model.settings.drag = model.settings.shake = 1;
            gravity->setValue(80);
            drag->setValue(1);
            shake->setValue(1);
        });
    }

    void sounds() {
        auto *master = section("sounds.playback", "Playback");
        toggle(*master, "Sound enabled", model.settings.sound,
               [this](bool value) { model.settings.sound = value; });
        soundStatus = label(*master, "");
        slider(*master, "Master volume", model.settings.masterVolume, 0, 1, .01,
               [this](float value) { model.settings.masterVolume = value; });
        static constexpr const char *pitchIds[] = {"natural", "musical", "fixed"};
        static constexpr const char *pitchNames[] = {"Natural", "Musical", "Fixed"};
        const auto pitchIndex = model.settings.pitchVariation == "musical" ? 1
                                : model.settings.pitchVariation == "fixed" ? 2
                                                                           : 0;
        select(*master, "Pitch variation", {std::begin(pitchNames), std::end(pitchNames)},
               pitchNames[pitchIndex], [this](std::size_t index, std::string_view) {
                   if (index < std::size(pitchIds))
                       model.settings.pitchVariation = pitchIds[index];
               });
        label(*master, "Effects Off mutes event sounds; Reduced motion does not.");
        toggle(*master, "Typing sounds", model.settings.typingSounds,
               [this](bool value) { model.settings.typingSounds = value; });
        slider(*master, "Typing pitch (semitones)", model.settings.typingPitch,
               -Settings::typingPitchLimit, Settings::typingPitchLimit, 1,
               [this](float value) { model.settings.typingPitch = int(value); });
        label(*master, "Lower pitch for a deeper tap, or raise it for a brighter one. "
                       "0 keeps the original pitch. Typing sounds use Master volume.");
        auto *cues = section("sounds.cues", "Event cues");
        label(*cues, "Each event has its own switch, volume and pitch. Play previews the selected "
                     "sound even if its event is off. Sound enabled, Effects and volume still apply.");
        const auto addCue = [&](const std::string &name, const Cue &cue) {
            auto caption = name;
            if (!caption.empty())
                caption.front() =
                    static_cast<char>(std::toupper(static_cast<unsigned char>(caption.front())));
            auto group = column(12);
            toggle(*group, caption + " sounds", cue.enabled,
                   [this, name](bool value) { model.settings.cues.at(name).enabled = value; });
            auto *picker = row(*group, false);
            picker->setAlign(FlexAlign::End);
            const bool clear = hasClearCueSound(name);
            const char *defaultLabel = clear ? cueSoundOptions[0].second : "Default";
            std::vector<std::string> options;
            options.reserve(std::size(cueSoundOptions));
            options.emplace_back(defaultLabel);
            for (auto i = std::size_t(clear ? CueSound::Clear : CueSound::Bubble);
                 i < std::size(cueSoundOptions); ++i)
                options.emplace_back(cueSoundOptions[i].second);
            const std::string_view selected =
                cue.sound == CueSound::Soft || (!clear && cue.sound == CueSound::Clear)
                    ? defaultLabel
                    : cueSoundOptions[std::size_t(cue.sound)].second;
            auto *sound = select(*picker, caption + " sound", std::move(options), selected,
                                 [this, name, clear](std::size_t choice, std::string_view) {
                                     model.settings.cues.at(name).sound =
                                         CueSound(choice + (!clear && choice != 0));
                                 });
            auto *field = static_cast<Flex *>(sound->parent());
            field->setFillWidth(false);
            field->setFlexGrow(1);
            button(*picker, "Play " + name, [this, name] { model.cuePreviewPending = name; });
            slider(*group, caption + " volume", cue.volume, 0, 1, .01,
                   [this, name](float value) { model.settings.cues.at(name).volume = value; });
            slider(*group, caption + " pitch", cue.pitch, .25, 4, .01,
                   [this, name](float value) { model.settings.cues.at(name).pitch = value; });
            cues->addChild(std::move(group));
        };
        for (const auto event : chatSoundEvents)
            if (const auto it = model.settings.cues.find(std::string(event));
                it != model.settings.cues.end())
                addCue(it->first, it->second);
        for (const auto &[name, cue] : model.settings.cues)
            if (hasCueSoundChoice(name) && !hasClearCueSound(name))
                addCue(name, cue);
    }

    void color(Flex &parent, const std::string &name) {
        auto existing = model.settings.nickColors.find(name);
        const std::string value =
            existing == model.settings.nickColors.end() ? "" : existing->second;
        auto *field = text(parent, name + " color (#RRGGBB)", value, {});
        field->setPlaceholder("Empty uses the nick palette");
        field->setOnChange([this, name, field](const std::string &next) {
            const bool valid = next.empty() || colorValid(next);
            field->setInvalid(!valid);
            if (valid) {
                invalidFields.erase(field);
                if (next.empty())
                    model.settings.nickColors.erase(name);
                else
                    model.settings.nickColors[name] = next;
            } else
                invalidFields.insert(field);
        });
        if (!value.empty() && !colorValid(value)) {
            field->setInvalid(true);
            invalidFields.insert(field);
        }
    }

    std::string foolNetworkCaption(std::string_view key) const {
        if (key.empty())
            return "All networks";
        const auto profile = std::ranges::find(model.servers, key, &ServerConfig::name);
        if (profile == model.servers.end())
            return std::string(key) + " (not configured)";
        const auto caption = networkCaption(*profile);
        return caption == key ? std::string(key) : std::string(caption) + " · " + std::string(key);
    }

    void refreshFoolNetworks(std::string selected) {
        auto &editor = foolEditor;
        editor.scopes = {{}};
        for (const auto &profile : model.servers)
            editor.scopes.push_back(profile.name);
        for (const auto &rule : model.settings.foolRules)
            if (std::ranges::find(editor.scopes, rule.server) == editor.scopes.end())
                editor.scopes.push_back(rule.server);
        if (std::ranges::find(editor.scopes, selected) == editor.scopes.end())
            editor.scopes.push_back(selected);
        std::vector<std::string> captions;
        captions.reserve(editor.scopes.size());
        for (const auto &key : editor.scopes)
            captions.push_back(foolNetworkCaption(key));
        editor.network->setOptions(std::move(captions));
        editor.network->setSelectedIndexSilently(std::ranges::find(editor.scopes, selected) -
                                                 editor.scopes.begin());
    }

    void foolRuleError(std::string_view error) {
        foolEditor.nick->setInvalid(!error.empty());
        foolEditor.error->setText(error);
        foolEditor.error->setVisible(!error.empty());
        foolEditor.error->setParticipatesInLayout(!error.empty());
    }

    void editFoolRule(std::optional<std::size_t> selected, bool focus = true) {
        auto &editor = foolEditor;
        editor.editing = selected;
        const auto *rule = selected ? &model.settings.foolRules[*selected] : nullptr;
        const auto buffer = model.buffers.find(model.activeBuffer);
        const auto activeNetwork = buffer != model.buffers.end() ? buffer->second.server : "";
        refreshFoolNetworks(rule ? rule->server : activeNetwork);
        editor.nick->setValue(rule ? rule->nick : "");
        const auto treatment = rule && rule->display ? 1 + std::size_t(*rule->display) : 0;
        editor.treatment->setSelectedIndexSilently(treatment);
        editor.apply->setText(rule ? "Update fool rule" : "Add to Fools");
        for (auto *action : {editor.remove, editor.cancel}) {
            action->setVisible(rule != nullptr);
            action->setParticipatesInLayout(rule != nullptr);
        }
        foolRuleError("");
        if (focus && dispatcher)
            dispatcher->setFocus(editor.nick->inputArea());
    }

    void refreshFoolRuleList() {
        auto &list = *foolEditor.list;
        while (!list.children().empty())
            detach(list.children().back().get(), list);
        const bool index = std::exchange(indexingSettings, false);
        const auto &rules = model.settings.foolRules;
        if (rules.empty())
            label(list, "No fool rules.");
        for (std::size_t i = 0; i < rules.size(); ++i) {
            const auto &rule = rules[i];
            const auto style = rule.display
                                   ? std::string(foolTreatmentNames[std::size_t(*rule.display)])
                                   : foolDefaultLabel(model.settings.foolDisplay);
            const auto caption =
                rule.nick + " | " + foolNetworkCaption(rule.server) + " | " + style;
            auto *edit =
                button(list, caption, [this, i] { editFoolRule(i); }, ButtonVariant::Ghost);
            edit->setFillWidth(true);
            edit->setMinWidth(0);
            edit->setContentAlign(ButtonContentAlign::Start);
            edit->setTooltip(caption);
        }
        indexingSettings = index;
    }

    void foolRuleSettings(Flex &parent) {
        foolEditor = {};
        auto &editor = foolEditor;
        editor.nick = text(parent, "Fools", "", [this](const std::string &) { foolRuleError(""); });
        if (catalogOnly)
            return;
        editor.nick->setPlaceholder("Nickname");
        const bool index = std::exchange(indexingSettings, false);
        editor.network = select(parent, "Fool network", {}, "",
                                [this](std::size_t, std::string_view) { foolRuleError(""); });
        std::vector<std::string> treatments{"Use default"};
        treatments.insert(treatments.end(), std::begin(foolTreatmentNames),
                          std::end(foolTreatmentNames));
        editor.treatment = select(parent, "Treatment", std::move(treatments), "Use default", {});
        editor.error = label(parent, "");
        editor.error->setColor(colorSpecFromRole(ColorRole::Error));
        auto *actions = row(parent);
        const auto apply = [this] {
            auto &editor = foolEditor;
            auto &rules = model.settings.foolRules;
            auto *existing = editor.editing ? &rules[*editor.editing] : nullptr;
            const auto &nick = editor.nick->value();
            if (!irc::validNickname(nick) && (!existing || nick != existing->nick)) {
                foolRuleError("Enter a valid IRC nickname.");
                return;
            }
            const auto &server = editor.scopes[editor.network->selectedIndex()];
            const auto mapping =
                server.empty() ? std::string_view{"ascii"} : foolCaseMapping(model, server);
            if ((!existing || nick != existing->nick || server != existing->server) &&
                std::ranges::any_of(rules, [&](const auto &rule) {
                    return &rule != existing && rule.server == server &&
                           irc::casefoldEqual(rule.nick, nick, mapping);
                })) {
                foolRuleError("That nickname already has a rule for this network scope.");
                return;
            }
            const auto treatment = editor.treatment->selectedIndex();
            FoolRule rule{nick, server,
                          treatment ? std::optional(FoolDisplay(treatment - 1)) : std::nullopt};
            if (existing)
                *existing = std::move(rule);
            else
                setFoolRule(model, std::move(rule));
            editFoolRule(std::nullopt);
            refreshFoolRuleList();
        };
        editor.apply = button(*actions, "Add to Fools", apply);
        editor.nick->setOnSubmit([apply](const std::string &) { apply(); });
        editor.remove = button(
            *actions, "Remove from Fools",
            [this] {
                auto &rules = model.settings.foolRules;
                rules.erase(rules.begin() + *foolEditor.editing);
                editFoolRule(std::nullopt);
                refreshFoolRuleList();
            },
            ButtonVariant::Destructive);
        editor.cancel = button(
            *actions, "Cancel edit", [this] { editFoolRule(std::nullopt); }, ButtonVariant::Ghost);
        label(parent, "Select a rule below to edit or remove it.");
        auto list = column(4);
        editor.list = list.get();
        parent.addChild(std::move(list));
        indexingSettings = index;
        editFoolRule(std::nullopt, false);
        refreshFoolRuleList();
    }

    void showChatAgentTestStatus(std::string_view message = {}, bool error = false) {
        chatAgentTestButton->setEnabled(!chatAgentTest && !model.settings.chatSummary.command.empty());
        chatAgentTestStatus->setText(message);
        chatAgentTestStatus->setColor(
            colorSpecFromRole(error ? ColorRole::Error : ColorRole::OnSurfaceVariant));
        chatAgentTestStatus->setVisible(!message.empty());
        chatAgentTestStatus->setParticipatesInLayout(!message.empty());
    }

    void updateChatAgentModelSelection() {
        const auto &id = model.settings.chatSummary.model;
        const auto selected = std::ranges::find(chatAgentModels, id, &ChatSummaryModel::id);
        if (id.empty())
            chatAgentModelPicker->setSelectedIndexSilently(0);
        else if (selected == chatAgentModels.end()) {
            chatAgentModelPicker->clearSelection();
            chatAgentModelPicker->setPlaceholder("Choose an advertised model");
        } else {
            chatAgentModelPicker->setSelectedIndexSilently(1 + (selected - chatAgentModels.begin()));
        }
    }

    void updateChatAgentModels() {
        std::vector<std::string> options;
        options.reserve(chatAgentModels.size() + 1);
        options.emplace_back("Agent default");
        for (const auto &model : chatAgentModels)
            options.push_back(model.label.empty() || model.label == model.id
                                  ? model.id : model.label + " · " + model.id);
        chatAgentModelPicker->setOptions(std::move(options));
        setSummaryVisible(*chatAgentModelPicker->parent(), !chatAgentModels.empty());
        updateChatAgentModelSelection();
    }

    void resetChatAgentTest(bool agentChanged) {
        chatAgentTest.reset();
        if (agentChanged) {
            chatAgentModels.clear();
            updateChatAgentModels();
        } else {
            updateChatAgentModelSelection();
        }
        showChatAgentTestStatus();
    }

    void chatSummarySettings() {
        const auto &summary = model.settings.chatSummary;
        auto *group = section("chat.summary", "Chat summaries",
                              "When you summarize a conversation, recent retained messages are "
                              "sent to the configured agent and its provider. "
                              "Only run agents you trust.");
        text(*group, "Agent command", summary.command, [this](const std::string &value) {
            model.settings.chatSummary.command = value;
            resetChatAgentTest(true);
        });
        label(*group, "Leave blank to disable summaries. The command uses shell-style quoting but "
                      "does not run in a shell.");
        label(*group, "OMP: omp --mode acp --no-tools --no-session");
        label(*group, "Codex: codex-acp. Claude: claude-agent-acp. Install the ACP adapter first.");
        text(*group, "Agent work directory", summary.workDirectory, [this](const std::string &value) {
            model.settings.chatSummary.workDirectory = value;
            resetChatAgentTest(true);
        });
        label(*group, "Absolute path to the folder where the command and ACP session run. Leave "
                      "blank to use a private temporary directory.");
        chatAgentTestButton = button(*group, "Test agent", [this] {
            const auto &settings = model.settings.chatSummary;
            chatAgentModels.clear();
            updateChatAgentModels();
            chatAgentTest = ChatSummaryRequest::testAgent(settings.command, settings.model,
                                                          settings.workDirectory);
            showChatAgentTestStatus("Connecting and requesting models…");
        });
        chatAgentTestStatus = label(*group, "");
        chatAgentModelPicker =
            select(*group, "Discovered models", {}, "", [this](std::size_t selected, std::string_view) {
                if (selected <= chatAgentModels.size()) {
                    auto &id = model.settings.chatSummary.model;
                    id = selected ? chatAgentModels[selected - 1].id : "";
                    chatAgentModelInput->setValue(id);
                    showChatAgentTestStatus();
                }
            });
        chatAgentModelInput =
            text(*group, "Default model", summary.model, [this](const std::string &value) {
                model.settings.chatSummary.model = value;
                resetChatAgentTest(false);
            });
        label(*group, "Choose a discovered model or enter its exact ACP ID. Leave blank for the "
                      "agent’s default.");
        integer(*group, "Messages to summarize", summary.messageCount,
                ChatSummarySettings::minMessages, ChatSummarySettings::maxMessages,
                [this](int value) { model.settings.chatSummary.messageCount = value; });
        label(*group, "Use a value from 1 to 2000.");
        updateChatAgentModels();
        showChatAgentTestStatus(chatAgentTest ? "Connecting and requesting models…" : "");
    }

    void chat() {
        auto *uploads = section("chat.uploads", "Uploads");
        const auto uploadGroup = [this, uploads](std::string_view title) -> Flex & {
            auto body = column(8);
            auto &fields = *body;
            label(fields, title, true);
            uploads->addChild(std::move(body));
            return fields;
        };
        auto &defaults = uploadGroup("Defaults");
        std::vector<std::string> providers;
        for (int i = 0; i <= int(UploadProvider::Chibisafe); ++i)
            providers.emplace_back(uploadProviderLabel(UploadProvider(i)));
        select(defaults, "Default file host", providers,
               std::string(uploadProviderLabel(model.settings.uploads.provider)),
               [this](std::size_t index, std::string_view) {
                   auto &config = model.settings.uploads;
                   const auto provider = UploadProvider(index);
                   if (config.provider != provider &&
                       (tokenUploadProvider(provider) || tokenUploadProvider(config.provider))) {
                       config.customEndpoint = tokenUploadProvider(provider) ? ""
                                                                             : UploadConfig{}.customEndpoint;
                       config.username.clear();
                       config.password.clear();
                       config.passwordRef.clear();
                   }
                   config.provider = provider;
                   config.maxBytes = std::min(config.maxBytes, uploadProviderLimit(provider));
                   rebuildPage();
               });
        integer(defaults, "Upload size limit (MiB)", int(model.settings.uploads.maxBytes / 1048576),
                1, int(uploadProviderLimit(model.settings.uploads.provider) / 1048576),
                [this](int value) { model.settings.uploads.maxBytes = uint64_t(value) * 1048576; });
        label(defaults, "Files leave this device only after you confirm the upload. "
                        "Links are never sent automatically.")
            ->setColor(colorSpecFromRole(ColorRole::OnSurface));
        label(defaults, "PNG, JPEG, GIF, and WebP images are prepared without identifying metadata. "
                        "Other formats are flagged in the review. Large still images can be reduced "
                        "when that produces a smaller file.")
            ->setColor(colorSpecFromRole(ColorRole::OnSurface));
        const auto provider = model.settings.uploads.provider;
        if (provider == UploadProvider::CrafterBin || provider == UploadProvider::Custom) {
            auto &policy = uploadGroup("Visibility & retention");
            toggle(policy, "Secret / unlisted upload", model.settings.uploads.secret,
                   [this](bool value) { model.settings.uploads.secret = value; });
            auto *expiry = text(policy, "Expiry hours (empty means host default)",
                                model.settings.uploads.expiryHours, {});
            expiry->setOnChange([this, expiry](const std::string &value) {
                auto next = model.settings.uploads;
                next.expiryHours = value;
                const bool valid = validateUploadConfig(next).empty();
                expiry->setInvalid(!valid);
                if (valid) {
                    model.settings.uploads.expiryHours = value;
                    invalidFields.erase(expiry);
                } else
                    invalidFields.insert(expiry);
            });
            const auto description =
                provider == UploadProvider::Custom
                    ? "Custom uploads always request an unlisted link. Secret and expiry are "
                      "compatibility fields; your endpoint decides whether to honor them."
                    : "Unlisted is not private. Anyone with the link may be able to open it. "
                      "Host retention is separate from local chat history.";
            label(policy, description)->setColor(colorSpecFromRole(ColorRole::OnSurface));
        } else if (provider == UploadProvider::Litterbox) {
            auto &policy = uploadGroup("Visibility & retention");
            select(policy, "Litterbox retention", {"1h", "12h", "24h", "72h"},
                   model.settings.uploads.litterboxExpiry,
                   [this](std::size_t, std::string_view value) {
                       model.settings.uploads.litterboxExpiry = value;
                   });
            label(policy, "Anyone with the link may be able to open it. The retention setting "
                          "applies to the host, not local chat history.")
                ->setColor(colorSpecFromRole(ColorRole::OnSurface));
        } else if (provider == UploadProvider::Soju) {
            label(uploadGroup("Account file host"),
                  "Uses the conversation’s authenticated soju FILEHOST. The account’s trusted "
                  "hostname can allow a separate host; there is no public-host fallback. "
                  "The host receives your soju credentials over HTTPS and controls link access "
                  "and retention.")
                ->setColor(colorSpecFromRole(ColorRole::OnSurface));
        } else {
            label(uploadGroup("Visibility & retention"),
                  "Anyone with the link may be able to open it. The host controls retention "
                  "independently of local chat history.")
                ->setColor(colorSpecFromRole(ColorRole::OnSurface));
        }
        if (provider == UploadProvider::Custom || tokenUploadProvider(provider)) {
            auto &connection = uploadGroup("Endpoint & authentication");
            auto &config = model.settings.uploads;
            const bool token = tokenUploadProvider(provider);
            auto *endpoint = text(connection, token ? "HTTPS instance or upload endpoint"
                                                    : "Custom HTTPS endpoint",
                                  config.customEndpoint, {});
            Input *username = nullptr;
            if (!token)
                username = text(connection, "Custom HTTP username", config.username,
                                [this](const std::string &value) {
                                    model.settings.uploads.username = value;
                                });
            auto *password = text(connection, token ? "API token" : "Custom upload password",
                                  config.password, {}, true);
            if (!config.passwordRef.empty())
                password->setPlaceholder("Saved in system keyring");
            password->setOnChange([this, password](const std::string &value) {
                auto next = model.settings.uploads;
                next.password = value;
                const bool valid = validateUploadConfig(next).empty() && value.size() <= 16384;
                password->setInvalid(!valid);
                if (valid) {
                    model.settings.uploads.password = value;
                    model.settings.uploads.passwordRef.clear();
                    password->setPlaceholder("");
                    invalidFields.erase(password);
                } else
                    invalidFields.insert(password);
            });
            if (!config.passwordRef.empty())
                button(connection, token ? "Clear saved API token" : "Clear saved upload password",
                       [this] {
                           model.settings.uploads.password.clear();
                           model.settings.uploads.passwordRef.clear();
                           rebuildPage();
                       });
            endpoint->setOnChange([this, endpoint, username, password](const std::string &value) {
                auto &config = model.settings.uploads;
                auto next = config;
                next.customEndpoint = value;
                const bool valid = validateUploadConfig(next).empty();
                endpoint->setInvalid(!valid);
                if (valid) {
                    if (!sameUploadAuthority(config.customEndpoint, value)) {
                        config.username.clear();
                        config.password.clear();
                        config.passwordRef.clear();
                        if (username)
                            username->setValue("");
                        password->setValue("");
                        password->setPlaceholder("");
                        password->setInvalid(false);
                        invalidFields.erase(password);
                    }
                    config.customEndpoint = value;
                    invalidFields.erase(endpoint);
                } else
                    invalidFields.insert(endpoint);
            });
            if (token) {
                label(connection, provider == UploadProvider::Zipline
                                      ? "An instance origin uses /api/upload."
                                      : "An instance origin uses /api/v1/upload. For Chibisafe v6, "
                                        "enter the full /api/upload endpoint.")
                    ->setColor(colorSpecFromRole(ColorRole::OnSurface));
            }
            label(connection, "Changing the HTTPS host or port clears saved credentials. "
                              "The token or password is saved in the system keyring.")
                ->setColor(colorSpecFromRole(ColorRole::OnSurface));
        }
        auto *presence = section("chat.typing", "Typing & events");
        const char *modes[] = {"All", "Smart", "Hidden"};
        select(*presence, "Join, quit & nickname changes", {"All", "Smart", "Hidden"},
               modes[std::clamp(int(model.settings.presence), 0, 2)],
               [this](std::size_t index, std::string_view) {
                   model.settings.presence = PresenceMode(index);
               });
        label(*presence, "Also covers other network events. Smart shows recent participants. "
                         "Each channel can override this setting.");
        toggle(*presence, "Send typing indicators", model.settings.typingSend,
               [this](bool value) { model.settings.typingSend = value; });
        toggle(*presence, "Show typing indicators", model.settings.typingReceive,
               [this](bool value) { model.settings.typingReceive = value; });
        integer(*presence, "Idle auto-away (minutes; 0 disables)", model.settings.idleAwayMinutes,
                0, 1440, [this](int value) { model.settings.idleAwayMinutes = value; });
        label(*presence, "Requires a Wayland compositor with idle notifications. Manual away "
                         "status is left alone.");
        auto *people = section("chat.people", "Friends & fools");
        label(*people, "Enter friends’ nicknames separated by spaces.");
        text(*people, "Friends", joined(model.settings.friends), [this](const std::string &value) {
            const auto parsed = words(value);
            model.settings.friends = {parsed.begin(), parsed.end()};
        });
        foolRuleSettings(*people);
        static constexpr const char *foolStyles[] = {"Minimized", "Blurred", "Dimmed", "Hidden"};
        select(*people, "Fool messages", {std::begin(foolStyles), std::end(foolStyles)},
               foolStyles[std::clamp(int(model.settings.foolDisplay), 0, 3)],
               [this](std::size_t index, std::string_view) {
                   if (index < std::size(foolStyles)) {
                       model.settings.foolDisplay = FoolDisplay(index);
                       refreshFoolRuleList();
                   }
               });
        toggle(*people, "Count fool messages as unread", model.settings.foolUnread,
               [this](bool value) { model.settings.foolUnread = value; });
        label(*people, "Fools never trigger notifications, sounds, typing or effects. Hidden "
                       "messages are still saved. Minimized and blurred messages open for reading "
                       "only. Always hidden rules cannot be shown by a conversation override.");
        auto *colors = section("chat.colors", "Nick colors");
        indexingSettings = false;
        for (const auto &[name, value] : model.settings.nickColors) {
            if (catalogOnly)
                break;
            (void)value;
            auto group = column(4);
            color(*group, name);
            button(*group, "Remove " + name, [this, name] {
                model.settings.nickColors.erase(name);
                rebuildPage();
            });
            colors->addChild(std::move(group));
        }
        indexingSettings = true;
        label(*colors, "Add overrides from a member's context menu.");
        auto *history = section("chat.history", "History");
        integer(*history, "Retention days (1–3650)", model.settings.retentionDays, 1, 3650,
                [this](int value) { model.settings.retentionDays = value; });
        integer(*history, "Messages in memory / saved history (200–100000)",
                model.settings.maxMessages, 200, 100000,
                [this](int value) { model.settings.maxMessages = value; });
        label(*history, "These limits apply to memory and saved local history. Chat history can "
                        "be cleared without deleting server logs or remote history.");
        button(
            *history, "Clear saved chat history…", [this] { clearHistory(); },
            ButtonVariant::Destructive);
        chatSummarySettings();
        auto *attention = section("chat.notifications", "Highlight rules");
        label(*attention, "Match a word or phrase without regard to case. Rules are applied to new "
                          "messages and replay as they arrive. An exception suppresses only its rule.");
        const auto &rules = model.settings.notifications.rules;
        indexingSettings = false;
        for (std::size_t i = 0; !catalogOnly && i < rules.size(); ++i) {
            const auto &rule = rules[i];
            auto group = column(4);
            text(*group, "Highlight word or phrase", rule.phrase,
                 [this, i](const std::string &value) {
                     model.settings.notifications.rules[i].phrase = value;
                 });
            text(*group, "Exceptions (comma-separated words or phrases)", rule.exception,
                 [this, i](const std::string &value) {
                     model.settings.notifications.rules[i].exception = value;
                 });
            std::vector<std::string> options{"All networks"};
            size_t selected = 0;
            for (const auto &network : model.servers) {
                if (rule.network == network.name)
                    selected = options.size();
                options.push_back(network.name);
            }
            if (!rule.network.empty() && !selected) {
                selected = options.size();
                options.push_back(rule.network);
            }
            auto *scope = select(*group, "Rule network", std::move(options), {},
                                 [this, i](size_t index, std::string_view value) {
                                     auto &rule = model.settings.notifications.rules[i];
                                     rule.network = index ? std::string(value) : std::string{};
                                     if (!index)
                                         rule.target.clear();
                                     rebuildPage(false);
                                 });
            scope->setSelectedIndexSilently(selected);
            if (selected)
                text(*group, "Channel or DM nick (optional)", rule.target,
                     [this, i](const std::string &value) {
                         model.settings.notifications.rules[i].target = value;
                     });
            button(*group, "Remove rule " + std::to_string(i + 1), [this, i] {
                auto &rules = model.settings.notifications.rules;
                rules.erase(rules.begin() + i);
                rebuildPage();
            });
            attention->addChild(std::move(group));
        }
        indexingSettings = true;
        button(*attention, "Add highlight rule", [this] {
            model.settings.notifications.rules.emplace_back();
            rebuildPage();
        });
    }

    std::string_view networkCaption(const ServerConfig &profile) const {
        return serverDisplayName(model, profile.name);
    }

    std::string_view networkParentCaption(const ServerConfig &profile) const {
        if (profile.sojuParent.empty())
            return {};
        return serverDisplayName(model, profile.sojuParent);
    }

    std::vector<std::string> networkLabels() {
        networkOptions.clear();
        std::vector<std::string> result;
        for (const auto &profile : model.servers) {
            networkOptions.push_back({profile.name, std::string(networkCaption(profile)),
                                      std::string(networkParentCaption(profile))});
            result.push_back(networkOptions.back().caption);
        }
        for (std::size_t i = 0; i < networkOptions.size(); ++i) {
            const auto &entry = networkOptions[i];
            const bool duplicate =
                std::count_if(networkOptions.begin(), networkOptions.end(), [&](const auto &other) {
                    return other.caption == entry.caption;
                }) > 1;
            if (duplicate && !entry.parentCaption.empty())
                result[i] += " · " + entry.parentCaption;
        }
        std::vector<std::size_t> ordinals(result.size());
        for (std::size_t i = 0; i < result.size(); ++i)
            if (std::count(result.begin(), result.end(), result[i]) > 1)
                ordinals[i] = std::count(result.begin(), result.begin() + i, result[i]) + 1;
        for (std::size_t i = 0; i < result.size(); ++i)
            if (ordinals[i])
                result[i] += " (" + std::to_string(ordinals[i]) + ")";
        return result;
    }

    std::vector<std::string> identityNames() const {
        std::vector<std::string> result;
        for (const auto &identity : model.identities)
            result.push_back(identity.name);
        return result;
    }

    void addIdentity() {
        Identity identity;
        for (std::size_t n = model.identities.size() + 1;; ++n) {
            identity.name = "identity" + std::to_string(n);
            if (std::none_of(model.identities.begin(), model.identities.end(),
                             [&](const auto &existing) { return existing.name == identity.name; }))
                break;
        }
        model.identities.push_back(std::move(identity));
        identityIndex = model.identities.size() - 1;
        if (networkIdentityPicker && serverIndex < model.servers.size()) {
            const auto names = identityNames();
            const auto found =
                std::find(names.begin(), names.end(), model.servers[serverIndex].identity);
            networkIdentityPicker->setOptions(names);
            if (found != names.end())
                networkIdentityPicker->setSelectedIndexSilently(std::size_t(found - names.begin()));
        }
    }

    std::string nextSetupName(const ServerConfig &server) const {
        const std::string base = server.sojuAccount || setupCustom ? server.host : "Libera";
        std::string name = base;
        for (std::size_t n = 2;
             std::any_of(model.servers.begin(), model.servers.end(),
                         [&](const auto &saved) { return saved.name == name; }) ||
             std::any_of(model.buffers.begin(), model.buffers.end(),
                         [&](const auto &buffer) { return buffer.second.server == name; });
             ++n)
            name = base + " " + std::to_string(n);
        return name;
    }

    void openSetup(std::string_view name, bool fromSettings = false,
                   const irc::LinkDestination *link = nullptr) {
        if (pendingSaveRequest)
            return;
        setup = {};
        setup[0].identity.nick.clear();
        setup[1].identity.nick.clear();
        setup[1].server.host.clear();
        setup[2].identity.username.clear();
        auto &account = setup[2].server;
        account.sojuAccount = true;
        account.bouncer = "soju";
        account.sasl = "PLAIN";
        account.host.clear();
        setupSoju = name == "add-soju-account";
        setupLink = setupCustom = link != nullptr;
        if (link) {
            auto &draft = setup[1];
            draft.server.host = link->host;
            draft.server.tls = link->tls;
            draft.port = std::to_string(link->port);
            draft.advanced = true;
            for (const auto &channel : link->channels) {
                if (!draft.channels.empty())
                    draft.channels += ' ';
                draft.channels += channel;
            }
        }
        setupFromSettings = fromSettings;
        const bool first = name == "first-run";
        beginPanel(first ? "first-run" : "add-connection",
                   first ? "Welcome to BlastIRC" : "Add connection", false);
        rebuildPage();
    }

    void proxyForm(Flex &parent, const std::optional<irc::ProxyConfig> &initial,
                   std::function<void(const std::optional<irc::ProxyConfig> &)> changed) {
        auto draft = std::make_shared<irc::ProxyConfig>(initial.value_or(irc::ProxyConfig{}));
        auto fields = column(8);
        auto *form = fields.get();
        const auto initialMode = !initial ? 0 : initial->type == irc::ProxyType::HttpConnect ? 1 : 2;
        auto *mode = select(parent, "Proxy type", {"Direct", "HTTP CONNECT", "SOCKS5"}, {}, {});
        mode->setSelectedIndexSilently(initialMode);
        parent.addChild(std::move(fields));
        auto *host = text(*form, "Proxy address", draft->host, {});
        auto *port = text(*form, "Proxy port", draft->port ? std::to_string(draft->port) : "", {});
        auto *user = text(*form, "Proxy username (optional)", draft->username, {});
        auto *pass = text(*form, "Proxy password (optional)", draft->password, {}, true);
        label(*form, "The proxy resolves the IRC server address. IRC TLS and certificate trust "
                     "still apply to that server. Uploads, previews, remote avatars, and DCC "
                     "are unavailable on proxied networks.");
        label(*form, "Proxy credentials are saved in the private configuration file and sent "
                     "unencrypted to the proxy. Use only a trusted proxy and network.");
        const auto clear = [draft, user, pass] {
            draft->username.clear();
            draft->password.clear();
            user->setValue("");
            pass->setValue("");
        };
        auto chooseProxy = [draft, form, port, clear, changed](std::size_t n, std::string_view) {
            setShown(*form, n != 0);
            if (!n) {
                clear();
                changed(std::nullopt);
                return;
            }
            const auto type = n == 1 ? irc::ProxyType::HttpConnect : irc::ProxyType::Socks5;
            if (draft->type != type)
                clear();
            draft->type = type;
            if (port->value().empty()) {
                draft->port = n == 1 ? 8080 : 1080;
                port->setValue(std::to_string(draft->port));
            }
            changed(*draft);
        };
        mode->setOnSelectionChanged(std::move(chooseProxy));
        host->setOnChange([draft, clear, changed](const std::string &value) {
            if (value != draft->host)
                clear();
            draft->host = value;
            changed(*draft);
        });
        port->setOnChange([draft, clear, changed](const std::string &value) {
            int number = 0;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), number);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size())
                number = 0;
            if (number != draft->port)
                clear();
            draft->port = number;
            changed(*draft);
        });
        user->setOnChange([draft, changed](const std::string &value) {
            draft->username = value;
            changed(*draft);
        });
        pass->setOnChange([draft, changed](const std::string &value) {
            draft->password = value;
            changed(*draft);
        });
        setShown(*form, initial.has_value());
    }

    void setupForm() {
        auto &draft = currentSetup();
        auto &server = draft.server;
        auto &identity = draft.identity;
        label(*page, "Add a connection now. You can edit it later in Settings → Networks.");
        select(*page, "Connection type", {"Direct IRC", "Soju account"},
               setupSoju ? "Soju account" : "Direct IRC",
               [this](std::size_t index, std::string_view) {
                   if (pendingSaveRequest || setupSoju == bool(index))
                       return;
                   setupSoju = bool(index);
                   rebuildPage();
               });
        if (setupSoju)
            label(*page, "These settings connect BlastIRC to your Soju account. Set upstream IRC "
                         "addresses and TLS separately in Manage Soju networks.");
        if (!setupSoju)
            select(*page, "Network preset", {"Libera.Chat (irc.libera.chat)", "Custom server"},
                   setupCustom ? "Custom server" : "Libera.Chat (irc.libera.chat)",
                   [this](std::size_t index, std::string_view) {
                       if (pendingSaveRequest || setupCustom == bool(index))
                           return;
                       setupCustom = bool(index);
                       rebuildPage();
                   });
        setupHost =
            setupSoju || setupCustom
                ? text(*page, setupSoju ? "Soju server address" : "Server address", server.host, {})
                : nullptr;
        auto privateProfile = column(8);
        auto *privateMain = privateProfile.get();
        setupUser = setupSoju ? text(*privateMain, "Account username", identity.username,
                                     [&identity, &draft](const std::string &value) {
                                         identity.username = value;
                                         draft.bindCredentials();
                                     })
                              : nullptr;
        setupNick = !setupSoju
                        ? text(*privateMain, "Nickname", identity.nick,
                               [&identity](const std::string &value) { identity.nick = value; })
                        : nullptr;
        page->addChild(std::move(privateProfile));

        auto authentication = column(8);
        auto *auth = authentication.get();
        if (setupSoju)
            page->addChild(std::move(authentication));
        auto advanced = column(8);
        auto *options = advanced.get();
        toggle(*page, "Advanced options", draft.advanced, [&draft, options](bool show) {
            draft.advanced = show;
            setShown(*options, show);
        });
        page->addChild(std::move(advanced));
        setupPort = text(*options, "Port (1–65535)", draft.port,
                         [&draft](const std::string &value) { draft.port = value; });
        auto *tlsWarning =
            label(*options, "Plaintext exposes messages and credentials, including the SASL "
                            "password, to anyone who can observe the connection.");
        tlsWarning->setColor(colorSpecFromRole(ColorRole::Error));
        toggle(*options, "TLS (recommended)", server.tls,
               [&server, &draft, this, tlsWarning](bool tls) {
                   if (draft.port == (server.tls ? "6697" : "6667")) {
                       draft.port = tls ? "6697" : "6667";
                       setupPort->setValue(draft.port);
                   }
                   server.tls = tls;
                   setShown(*tlsWarning, !tls);
               });
        setShown(*tlsWarning, !server.tls);
        if (!setupSoju) {
            options->addChild(std::move(authentication));
            text(*options, "Auto-join channels", draft.channels,
                 [&draft](const std::string &value) { draft.channels = value; });
            select(*options, "Legacy bouncer", {"none", "soju", "znc"}, server.bouncer,
                   [&server](std::size_t, std::string_view value) { server.bouncer = value; });
        }
        proxyForm(*options, server.proxy, [&server](const auto &proxy) { server.proxy = proxy; });

        auto *methodSelect =
            select(*auth, "Authentication method",
                   setupSoju ? std::vector<std::string>{"Password (SASL PLAIN)",
                                                        "Client certificate (EXTERNAL)",
                                                        "Management only (no SASL)"}
                             : std::vector<std::string>{"SASL PLAIN", "SASL EXTERNAL", "None"},
                   {}, {});
        methodSelect->setSelectedIndexSilently(server.sasl == "PLAIN"      ? 0
                                               : server.sasl == "EXTERNAL" ? 1
                                                                           : 2);
        auto *identityHelp = label(*page, "");
        auto *password = text(
            *auth, setupSoju ? "Account password" : "SASL password (PLAIN)", identity.password,
            [&identity, &draft](const std::string &value) {
                identity.password = value;
                draft.bindCredentials();
            },
            true);
        auto *certificate = text(*auth, "Client certificate path", identity.certificate,
                                 [&identity, &draft](const std::string &value) {
                                     identity.certificate = value;
                                     draft.bindCredentials();
                                 });
        auto *key = text(*auth, "Private key path (optional)", identity.key,
                         [&identity, &draft](const std::string &value) {
                             identity.key = value;
                             draft.bindCredentials();
                         });
        auto *pass = text(
            setupSoju ? *auth : *options,
            setupSoju ? "Control connection PASS (management only)"
                      : "Server password (this network only)",
            server.password,
            [&server, &draft](const std::string &value) {
                server.password = value;
                draft.bindCredentials();
            },
            true);
        auto *help = label(*auth, "");
        const auto updateAuth = [this, &draft, privateMain, identityHelp, password, certificate,
                                 key, pass, help] {
            const auto &method = draft.server.sasl;
            const bool fresh = draft.shared.empty();
            setShown(*privateMain, fresh);
            if (fresh) {
                identityHelp->setText("");
            } else {
                auto message = "Using saved identity “" + draft.shared + "” without changing it.";
                const auto profile = std::find_if(
                    model.identities.begin(), model.identities.end(),
                    [&](const auto &identity) { return identity.name == draft.shared; });
                if (profile != model.identities.end() && !profile->certificate.empty())
                    message += " Its client certificate may be presented over TLS even when "
                               "SASL is off.";
                identityHelp->setText(message);
            }
            setShown(*identityHelp, !fresh);
            setShown(*password->parent(), fresh && method == "PLAIN");
            setShown(*certificate->parent(), fresh && method == "EXTERNAL");
            setShown(*key->parent(), fresh && method == "EXTERNAL");
            setShown(*pass->parent(), !setupSoju || method.empty());
            help->setText(method == "PLAIN"      ? "Use TLS to keep the SASL password private."
                          : method == "EXTERNAL" ? "Client certificate authentication requires TLS."
                          : setupSoju ? "Management only does not attach upstream networks."
                                      : "");
            setShown(*help, !help->text().empty());
        };
        methodSelect->setOnSelectionChanged(
            [this, &server, &draft, pass, updateAuth](std::size_t index, std::string_view) {
                server.sasl = index == 0 ? "PLAIN" : index == 1 ? "EXTERNAL" : "";
                if (setupSoju && !server.sasl.empty()) {
                    server.password.clear();
                    pass->setValue("");
                    draft.bindCredentials();
                }
                updateAuth();
            });
        auto names = identityNames();
        Select *picker = nullptr;
        if (!names.empty()) {
            std::vector<std::string> choices{"New private identity"};
            for (const auto &name : names)
                choices.push_back("Reuse " + name);
            const auto selected = std::find(names.begin(), names.end(), draft.shared);
            const auto index = selected == names.end() ? 0 : 1 + (selected - names.begin());
            picker = select(*options, "Identity profile", std::move(choices), {},
                            [&draft, updateAuth, names = std::move(names)](std::size_t index,
                                                                           std::string_view) {
                                draft.shared = index ? names.at(index - 1) : "";
                                draft.bindCredentials();
                                updateAuth();
                            });
            picker->setSelectedIndexSilently(index);
        }
        label(*options, "Passwords are stored in the system keyring.");
        if (setupHost) {
            setupHost->setOnFocusLoss([&draft] { draft.bindCredentials(); });
            setupHost->setOnChange([this, &draft, password, certificate, key, pass, picker,
                                    host = setupHost, user = setupUser,
                                    updateAuth](const std::string &value) {
                host->setInvalid(false);
                draft.server.host = value;
                if (draft.credentialHost.empty() || draft.credentialHost == value)
                    return;
                draft.credentialHost.clear();
                draft.shared.clear();
                draft.server.password.clear();
                draft.identity.password.clear();
                draft.identity.certificate.clear();
                draft.identity.key.clear();
                for (auto *field : {password, certificate, key, pass})
                    field->setValue("");
                if (user) {
                    draft.identity.username.clear();
                    user->setValue("");
                }
                if (picker)
                    picker->setSelectedIndexSilently(0);
                updateAuth();
                setFeedback("Server address changed. Enter credentials for the new address.",
                            false);
            });
        }
        setShown(*options, draft.advanced);
        updateAuth();
    }

    static void setShown(Node &node, bool show) {
        node.setVisible(show);
        node.setParticipatesInLayout(show);
        node.setExcludeSubtreeFromTabOrder(!show);
    }

    void submitSetup(bool offline) {
        if (pendingSaveRequest)
            return;
        if (!offline) {
            const auto &draft = currentSetup();
            auto server = draft.server;
            auto fail = [this, &draft](std::string_view error, Input *field) {
                if (field == setupPort && !draft.advanced) {
                    currentSetup().advanced = true;
                    rebuildPage(false);
                    field = setupPort;
                }
                setFeedback(error);
                if (field) {
                    field->setInvalid(true);
                    if (dispatcher)
                        dispatcher->setFocus(field->inputArea());
                }
            };
            if (!setupSoju && !setupCustom)
                server.host = "irc.libera.chat";
            const auto parsed = std::from_chars(draft.port.data(),
                                                draft.port.data() + draft.port.size(), server.port);
            if (parsed.ec != std::errc{} || parsed.ptr != draft.port.data() + draft.port.size() ||
                server.port < 1 || server.port > 65535) {
                fail("Port must be between 1 and 65535.", setupPort);
                return;
            }
            server.name = nextSetupName(server);
            server.channels = words(draft.channels);
            if (setupSoju && !server.sasl.empty())
                server.password.clear();

            Model candidate;
            if (draft.shared.empty()) {
                auto &identity = candidate.identities.emplace_back(draft.identity);
                identity.name = server.name + " identity";
                for (std::size_t n = 2;
                     std::any_of(model.identities.begin(), model.identities.end(),
                                 [&](const auto &saved) { return saved.name == identity.name; });
                     ++n)
                    identity.name = server.name + " identity " + std::to_string(n);
                if (!setupSoju)
                    identity.username = identity.nick;
                if (server.sasl != "PLAIN")
                    identity.password.clear();
                if (server.sasl != "EXTERNAL") {
                    identity.certificate.clear();
                    identity.key.clear();
                }
                server.identity = identity.name;
            } else {
                server.identity = draft.shared;
                const auto existing =
                    std::find_if(model.identities.begin(), model.identities.end(),
                                 [&](const auto &profile) { return profile.name == draft.shared; });
                if (existing != model.identities.end())
                    candidate.identities.push_back(*existing);
            }
            candidate.servers.push_back(std::move(server));
            if (const auto error = validateServerProfile(candidate, 0); !error.empty()) {
                Input *field = nullptr;
                if (error.starts_with("Choose a nickname"))
                    field = setupNick;
                else if (error.find("address") != error.npos)
                    field = setupHost;
                else if (error.starts_with("Username") ||
                         error.starts_with("A soju control account"))
                    field = setupUser;
                fail(error, field);
                return;
            }
            model.connectionSetup.emplace(ConnectionSetup{
                std::move(candidate.servers.front()),
                draft.shared.empty() ? std::optional{std::move(candidate.identities.front())}
                                     : std::nullopt,
            });
        }
        pendingSaveRequest = ++model.settingsSaveRequest;
        model.actions.push_back(
            {offline ? "setup-offline" : "setup-connect", {}, {},
             !offline && setupLink ? "irc-link" : "", pendingSaveRequest});
        setFeedback(offline ? "Saving offline setup…" : "Saving connection…", false);
        setupConnect->setEnabled(false);
        if (saveButton)
            saveButton->setEnabled(false);
    }

    void connect(std::size_t index) {
        if (pendingSaveRequest)
            return;
        if (!addressesReviewed())
            return;
        if (!invalidFields.empty()) {
            setFeedback("Correct the highlighted fields before connecting.");
            return;
        }
        if (auto error = validateServerProfile(model, index); !error.empty()) {
            setFeedback(error);
            return;
        }
        const std::string name = model.servers[index].name;
        model.firstRun = false;
        save(name);
    }

    std::string sharingNetworks(std::string_view identity) const {
        std::string result;
        for (const auto &server : model.servers) {
            if (server.identity != identity)
                continue;
            if (!result.empty())
                result += ", ";
            result += std::string(networkCaption(server));
        }
        return result.empty() ? "No networks use this identity." : "Used by: " + result + ".";
    }

    void updateIdentityScope() {
        for (const auto &[control, index] : identityScopes) {
            if (index >= model.identities.size())
                continue;
            const auto &identity = model.identities[index];
            control->setText("Shared identity: " + identity.name + " · " + identity.nick + " (" +
                             identity.username + "). " + sharingNetworks(identity.name));
        }
    }

    bool networkIsLive(const ServerConfig &server) const {
        const auto runtime = model.networks.find(server.name);
        return runtime != model.networks.end() &&
               (runtime->second.retrying ||
                (runtime->second.state != "Disconnected" && runtime->second.state != "Failed"));
    }

    bool hasEndpointCredentials(const ServerConfig &server) const {
        if (!server.password.empty() || !server.passwordRef.empty())
            return true;
        const auto identity =
            std::find_if(model.identities.begin(), model.identities.end(),
                         [&](const auto &profile) { return profile.name == server.identity; });
        // A dormant shared credential can be activated by changing the authentication method
        // or TLS, so protect it even if the current connection does not send it.
        return identity != model.identities.end() &&
               (!identity->password.empty() || !identity->passwordRef.empty() ||
                !identity->certificate.empty() ||
                (server.sojuAccount && !server.sasl.empty()));
    }

    bool addressesReviewed() {
        std::erase_if(pendingAddresses, [&](const auto &draft) {
            return std::none_of(model.servers.begin(), model.servers.end(),
                                [&](const auto &server) { return server.name == draft.first; });
        });
        if (pendingAddresses.empty())
            return true;
        setFeedback("Review the changed server address before saving or connecting.");
        return false;
    }

    std::string connectionState(const ServerConfig &server) const {
        const auto runtime = model.networks.find(server.name);
        std::string state;
        if (!server.sojuEnabled && !server.sojuParent.empty())
            state = "Disabled locally";
        else if (runtime != model.networks.end())
            state = runtime->second.retrying ? "Retrying" : runtime->second.state;
        else if (!server.sojuParent.empty()) {
            const auto parent = model.networks.find(server.sojuParent);
            state = parent != model.networks.end() && parent->second.state == "Ready"
                        ? "Waiting for attachment"
                        : "Waiting for account connection";
        } else
            state = server.sojuEnabled ? "Not connected" : "Startup connection disabled";
        if (runtime != model.networks.end() && !runtime->second.error.empty())
            state += " — " + runtime->second.error;
        return std::string(networkCaption(server)) + ": " + state;
    }

    void updateConnectionStatus(const ServerConfig &server) {
        if (!connectionStatus)
            return;
        std::string text;
        if (!server.sojuParent.empty()) {
            const auto parent =
                std::find_if(model.servers.begin(), model.servers.end(),
                             [&](const auto &entry) { return entry.name == server.sojuParent; });
            if (parent != model.servers.end())
                text = connectionState(*parent) + "\n";
        }
        text += connectionState(server);
        if (server.sojuAccount)
            for (const auto &child : model.servers)
                if (child.sojuParent == server.name)
                    text += "\n" + connectionState(child);
        connectionStatus->setText(text);
    }

    std::string_view reviewableCertificate(std::string_view name) const {
        if (pendingSaveRequest)
            return {};
        const auto [failed, endpoint] = findCertificateReview(model, name);
        if (failed.empty())
            return {};
        if (pendingAddresses.contains(endpoint->name) ||
            (mode == "settings" && displayedServer && *displayedServer == endpoint->name &&
             certificatePort && invalidFields.contains(certificatePort)))
            return {};
        return failed;
    }

    void updateCertificateControls(const ServerConfig *profile) {
        if (certificateReview)
            setShown(*certificateReview, profile && !reviewableCertificate(profile->name).empty());
        if (certificateTrust) {
            const bool saved = profile && profile->tls && profile->trustedCertificate &&
                               profile->trustedCertificate->matches(profile->host, profile->port);
            setShown(*certificateTrust, saved);
            if (saved && certificateFingerprint->text() != profile->trustedCertificate->sha256)
                certificateFingerprint->setText(profile->trustedCertificate->sha256);
        }
    }

    void reviewCertificate(std::string_view name) {
        if (!confirmation.empty())
            return;
        const std::string failed(reviewableCertificate(name));
        if (failed.empty())
            return;
        const auto &network = model.networks.at(failed);
        const auto &certificate = *network.certificateChallenge;
        confirm(
            "review-certificate", "Trust this server certificate?",
            "TLS endpoint: " + certificateEndpoint(certificate) + "\nSHA-256 fingerprint:\n" +
                certificate.sha256 +
                "\n\nThis self-signed certificate was not verified by a trusted authority. "
                "Verify the full fingerprint with your server administrator through a "
                "separate trusted channel before choosing Trust. Trust saves this "
                "certificate for this endpoint and reconnects.",
            "Trust",
            [this, action = Action{"trust-certificate",
                                   failed,
                                   certificate.sha256,
                                   {},
                                   network.sessionGeneration}]() mutable {
                model.actions.push_back(std::move(action));
            },
            [this, origin = std::string(name), failed, certificate,
             generation = network.sessionGeneration] {
                if (reviewableCertificate(origin) != failed)
                    return false;
                const auto &current = model.networks.at(failed);
                const auto &challenge = *current.certificateChallenge;
                return current.sessionGeneration == generation &&
                       challenge.matches(certificate.host, certificate.port) &&
                       challenge.sha256 == certificate.sha256;
            });
    }

    Input *sharedIdentityText(Flex &parent, std::string_view name, std::size_t index,
                              std::string Identity::*member, bool password = false) {
        auto *field = text(parent, name, model.identities.at(index).*member, {}, password);
        sharedIdentityFields.push_back({field, index, member});
        field->setOnChange([this, index, member](const std::string &value) {
            auto &identity = model.identities.at(index);
            identity.*member = value;
            if (member == &Identity::password)
                identity.passwordRef.clear();
            for (const auto &other : sharedIdentityFields)
                if (other.index == index && other.member == member &&
                    other.control->value() != value)
                    other.control->setValue(value);
            updateIdentityScope();
        });
        if (password && !model.identities.at(index).passwordRef.empty())
            savedPassword(parent, "shared-password", [this, index] {
                auto &identity = model.identities.at(index);
                identity.password.clear();
                identity.passwordRef.clear();
                for (const auto &other : sharedIdentityFields)
                    if (other.index == index && other.member == &Identity::password)
                        other.control->setValue("");
            });
        return field;
    }
    void savedPassword(Flex &parent, std::string_view id, std::function<void()> remove) {
        label(parent, "Saved in the system keyring. Enter a new password to replace it.");
        button(
            parent, "Remove saved password",
            [this, remove = std::move(remove)] {
                remove();
                rebuildPage();
                setFeedback("Save to remove this password from the current configuration.");
            },
            ButtonVariant::Default, id);
    }
    void identityFields(Flex &parent, std::size_t index) {
        const auto &identity = model.identities.at(index);
        auto *nickname = text(parent, "Nickname", identity.nick, {});
        nickname->setInvalid(!irc::validNickname(identity.nick));
        nickname->setOnChange([this, index, nickname](const std::string &value) {
            model.identities.at(index).nick = value;
            nickname->setInvalid(!irc::validNickname(value));
            updateIdentityScope();
        });
        text(parent, "Backup nicknames", joined(identity.backupNicks),
             [this, index](const std::string &value) {
                 model.identities.at(index).backupNicks = words(value);
             });
        label(parent, "Comma-separated, in order of preference. Direct connections may reclaim "
                      "the preferred nickname. Bouncers manage their own nicknames.");
        sharedIdentityText(parent, "Username", index, &Identity::username);
        text(parent, "Real name", identity.realname, [this, index](const std::string &value) {
            model.identities.at(index).realname = value;
        });
        label(parent, "Shared identity credentials", true);
        sharedIdentityText(parent, "SASL password (PLAIN)", index, &Identity::password, true);
        label(parent, "Each network selects its own authentication method. Use TLS to keep "
                      "passwords private in transit.");
        text(parent, "Client certificate (PEM, EXTERNAL)", identity.certificate,
             [this, index](const std::string &value) {
                 model.identities.at(index).certificate = value;
             });
        text(parent, "Private key (PEM, EXTERNAL)", identity.key,
             [this, index](const std::string &value) { model.identities.at(index).key = value; });
    }

    void sojuAssociation(const std::string &legacy, Flex &parent) {
        // Individual catalog rows are only searchable in the live Settings tree.
        if (catalogOnly)
            return;
        for (const auto &account : model.servers) {
            if (!account.sojuAccount)
                continue;
            const auto runtime = model.networks.find(account.name);
            if (runtime == model.networks.end())
                continue;
            for (const auto &[id, info] : runtime->second.sojuNetworks) {
                const auto title = info.attributes.find("name");
                button(
                    parent,
                    "Associate with " + account.name + " / " +
                        (title == info.attributes.end() ? id : title->second) + " [" + id + "]",
                    [this, legacy, name = account.name, id] {
                        confirm(
                            "associate-soju", "Associate existing local profile?",
                            "Bind this exact local profile and its retained conversations to the "
                            "selected account and remote network ID? No remote network is created "
                            "or deleted. Shared identity credentials are not changed.",
                            "Associate profile", [this, legacy, name, id] {
                                model.actions.push_back(
                                    {"soju-associate-network", legacy, name, id});
                                rebuildPage();
                            });
                    },
                    ButtonVariant::Default,
                    "associate:" + std::to_string(account.name.size()) + ":" + account.name + id);
            }
        }
        label(parent, "Ambiguous legacy profiles are never merged automatically. Connect the "
                      "intended account to discover IDs, then explicitly associate this profile.");
    }

    void deleteSojuNetwork(const std::string &parent, const std::string &id) {
        confirm("delete-soju-network", "Delete remote soju network?",
                "Delete remote network [" + id +
                    "] from this soju account? This disconnects the "
                    "upstream network for all clients, not just BlastIRC. Local history, drafts, "
                    "queued-send recovery and read state are retained in the global conversation "
                    "picker.",
                "Delete remote network", [this, parent, id] {
                    model.actions.push_back({"soju-delete-network", parent, id, {}});
                });
    }

    void sojuManagement(const std::string &parent) {
        if (sojuEditParent != parent) {
            sojuEditParent = parent;
            sojuEditId.clear();
            sojuEditMode = false;
            sojuEditAttributes.clear();
            sojuEditChanges.clear();
        }
        auto *manager = section("networks.remote", "Remote soju networks");
        const auto found = model.networks.find(parent);
        const bool capable = found != model.networks.end() &&
                             found->second.caps.contains("soju.im/bouncer-networks") &&
                             found->second.state == "Ready";
        sojuStatus = label(*manager, "");
        label(*manager,
              "These settings control Soju’s connection to upstream IRC servers, not "
              "BlastIRC’s connection to Soju. Local attachment is independent of the upstream "
              "connection; remote deletion retains local conversation data.");
        button(*manager, "Refresh displayed catalog", [this] { rebuildPage(); });
        if (!catalogOnly && found != model.networks.end()) {
            indexingSettings = false;
            for (const auto &[id, info] : found->second.sojuNetworks) {
                const auto name = info.attributes.find("name");
                label(*manager,
                      (name == info.attributes.end() ? id : name->second) + " [" + id + "]", true);
                for (const auto &[key, value] : info.attributes)
                    if (key != "pass" && key != "sasl-password" && key != "password")
                        label(*manager, key + ": " + value);
                auto *actions = row(*manager);
                auto *edit = button(*actions, "Edit remote network", [this, id, info] {
                    sojuEditId = id;
                    sojuEditMode = true;
                    sojuEditAttributes = info.attributes;
                    sojuEditChanges.clear();
                    sojuEditAttributes.erase("pass");
                    sojuEditAttributes.erase("sasl-password");
                    rebuildPage();
                });
                edit->setEnabled(capable && !found->second.sojuMutationPending);
                sojuMutationButtons.push_back(edit);
                auto *remove = button(
                    *actions, "Delete remote network…",
                    [this, parent, id] { deleteSojuNetwork(parent, id); },
                    ButtonVariant::Destructive);
                remove->setEnabled(capable && !found->second.sojuMutationPending);
                sojuMutationButtons.push_back(remove);
                for (const auto &child : model.servers)
                    if (child.sojuParent == parent && child.sojuNetworkId == id)
                        toggle(*manager, "Attach this network locally", child.sojuEnabled,
                               [this, name = child.name](bool enabled) {
                                   model.actions.push_back(
                                       {"soju-set-enabled", name, enabled ? "1" : "0", {}});
                               });
            }
            indexingSettings = true;
        }
        button(*manager, "New remote network form", [this] {
            sojuEditId.clear();
            sojuEditMode = false;
            sojuEditAttributes.clear();
            sojuEditChanges.clear();
            rebuildPage();
        });
        label(*manager,
              !sojuEditMode ? "Create remote network" : "Edit remote network [" + sojuEditId + "]",
              true);
        for (const char *key : {"name", "host", "port", "nickname", "username", "realname", "pass",
                                "sasl", "sasl-username", "sasl-password"}) {
            const auto value = sojuEditAttributes.find(key);
            text(
                *manager, std::string("Remote ") + key,
                value == sojuEditAttributes.end() ? "" : value->second,
                [this, key = std::string(key)](const std::string &next) {
                    sojuEditAttributes[key] = next;
                    sojuEditChanges[key] = next;
                },
                std::string_view(key) == "pass" || std::string_view(key) == "sasl-password");
        }
        const auto tls = sojuEditAttributes.find("tls");
        auto *upstreamWarning = label(
            *manager, "Without upstream TLS, Soju can expose messages and credentials, including "
                      "the upstream SASL password, to anyone who can observe that connection.");
        upstreamWarning->setColor(colorSpecFromRole(ColorRole::Error));
        const bool upstreamTls = tls == sojuEditAttributes.end() || tls->second == "1";
        setShown(*upstreamWarning, !upstreamTls);
        toggle(*manager, "Remote TLS (Soju → upstream)", upstreamTls,
               [this, upstreamWarning](bool enabled) {
                   sojuEditAttributes["tls"] = enabled ? "1" : "0";
                   sojuEditChanges["tls"] = enabled ? "1" : "0";
                   setShown(*upstreamWarning, !enabled);
               });
        label(*manager, "Blank untouched password fields preserve existing remote passwords. "
                        "Editing a password to empty explicitly clears it. Server validation and "
                        "acknowledgements determine the result; sending a request is not success.");
        auto *submit = button(
            *manager, !sojuEditMode ? "Create remote network" : "Apply remote changes",
            [this, parent] {
                const auto current = model.networks.find(parent);
                if (sojuEditMode && (current == model.networks.end() ||
                                     !current->second.sojuNetworks.contains(sojuEditId))) {
                    setFeedback("The selected remote network is unavailable. No request was sent.");
                    return;
                }
                Action request;
                request.type = !sojuEditMode ? "soju-add-network" : "soju-change-network";
                request.buffer = parent;
                request.text = sojuEditId;
                request.attributes = sojuEditChanges;
                if (!sojuEditMode && !request.attributes.contains("tls"))
                    request.attributes["tls"] = "1";
                model.actions.push_back(std::move(request));
            },
            ButtonVariant::Primary);
        sojuSubmit = submit;
        submit->setEnabled(capable && !found->second.sojuMutationPending &&
                           (!sojuEditMode || found->second.sojuNetworks.contains(sojuEditId)));
        sojuMutationButtons.push_back(submit);
    }

    std::size_t resolveServer(const std::shared_ptr<std::string> &source) {
        const auto found = std::find_if(model.servers.begin(), model.servers.end(),
                                        [&](const auto &entry) { return entry.name == *source; });
        if (found == model.servers.end()) {
            setFeedback("This network profile was removed. Select another saved network.");
            return model.servers.size();
        }
        return std::size_t(found - model.servers.begin());
    }

    template <class Callback>
    auto onServer(std::shared_ptr<std::string> source, Callback callback) {
        return [this, source = std::move(source), callback = std::move(callback)](auto &&...args) {
            const auto index = resolveServer(source);
            if (index < model.servers.size())
                callback(index, std::forward<decltype(args)>(args)...);
        };
    }
    Input *serverPasswordField(Flex &parent, const std::shared_ptr<std::string> &source,
                               std::string_view name, const ServerConfig &server) {
        auto *field = text(parent, name, server.password,
                           onServer(source, [this](std::size_t i, const std::string &value) {
                               auto &profile = model.servers[i];
                               profile.password = value;
                               profile.passwordRef.clear();
                           }),
                           true);
        if (!server.passwordRef.empty())
            savedPassword(
                *static_cast<Flex *>(field->parent()), "server-password",
                onServer(source, [this](std::size_t i) {
                    auto &profile = model.servers[i];
                    profile.password.clear();
                    profile.passwordRef.clear();
                }));
        return field;
    }

    void connection() {
        auto *profiles = section("networks.saved", "Saved networks");
        if (!model.servers.empty()) {
            serverIndex = std::min(serverIndex, model.servers.size() - 1);
            auto labels = catalogOnly ? std::vector<std::string>{} : networkLabels();
            networkPicker =
                select(*profiles, "Network", std::move(labels), {},
                       [this](std::size_t index, std::string_view) {
                           if (index >= networkOptions.size())
                               return;
                           const auto key = networkOptions[index].key;
                           const auto selected =
                               std::find_if(model.servers.begin(), model.servers.end(),
                                            [&](const auto &entry) { return entry.name == key; });
                           if (selected != model.servers.end()) {
                               serverIndex = std::size_t(selected - model.servers.begin());
                               rebuildPage();
                           }
                       });
            networkPicker->setSelectedIndexSilently(serverIndex);
        }
        button(*profiles, "Add network", [this] { openSetup("add-server", true); });
        button(*profiles, "Add soju account", [this] { openSetup("add-soju-account", true); });
        if (model.servers.empty()) {
            label(*profiles,
                  "No networks saved. Add a network to connect, or keep using BlastIRC offline.");
            return;
        }
        serverIndex = std::min(serverIndex, model.servers.size() - 1);
        const std::size_t si = serverIndex;
        auto &server = model.servers[si];
        auto source = std::make_shared<std::string>(server.name);
        displayedServer = source;
        connectionStatus = label(*profiles, "");
        certificateReview = button(*profiles, "Review certificate…",
                                   [this, source] { reviewCertificate(*source); });
        updateCertificateControls(&server);
        updateConnectionStatus(server);
        auto *notifications = section("networks.notifications", "Notifications");
        std::vector<std::string> notificationOptions;
        for (auto level : notificationLevels)
            notificationOptions.emplace_back(notificationName(level));
        select(*notifications, "Default for this network", std::move(notificationOptions),
               notificationName(networkNotificationLevel(model.settings, server.name)),
               onServer(source, [this](size_t index, size_t option, std::string_view) {
                   auto &levels = model.settings.notifications.networks;
                   const auto &name = model.servers[index].name;
                   if (notificationLevels[option] == NotificationLevel::Direct)
                       levels.erase(name);
                   else
                       levels.insert_or_assign(name, notificationLevels[option]);
               }));
        label(*notifications, "DMs and highlights is the default. All also alerts for ordinary "
                              "channel messages. Silent keeps unreads without alerts. Muted "
                              "shows only highlight badges. Each conversation can override this.");
        const auto addProfile = [&] {
            if (server.sojuAccount || server.bouncer == "soju")
                return;
            auto *profile = section("networks.profile", "IRC profile");
            const auto scope = profilePublicationScope(model, server);
            auto fields = std::make_shared<map<string, string>>(server.profile);
            auto consent = std::make_shared<string>();
            if (!scope.empty() &&
                (server.profileConsent == scope || server.profileConsent == "-" + scope))
                *consent = server.profileConsent;
            auto *publish = toggle(
                *profile, "Publish my profile on this network",
                !scope.empty() && *consent == scope,
                onServer(source, [this, consent](std::size_t index, bool enabled) {
                    const auto &network = model.servers.at(index);
                    const auto scope = profilePublicationScope(model, network);
                    if (!scope.empty()) {
                        if (enabled)
                            *consent = scope;
                        else if (network.profileConsent == scope ||
                                 network.profileConsent == "-" + scope)
                            *consent = "-" + scope;
                        else
                            consent->clear();
                    }
                }));
            publish->setEnabled(!scope.empty());
            label(*profile, "Apply IRC profile to save and publish on supported networks. Other "
                            "users can see published fields. Clearing a field or turning "
                            "publication off asks the network to remove that information.");
            constexpr const char *labels[] = {"Avatar (HTTPS URL)", "Display name",
                                              "Color (#RGB or #RRGGBB)", "Time zone (IANA)"};
            for (std::size_t field = 0; field < std::size(profileKeys); ++field) {
                const auto *key = profileKeys[field];
                const auto value = fields->find(key);
                text(*profile, labels[field], value == fields->end() ? "" : value->second,
                     [fields, key](const std::string &value) { (*fields)[key] = value; });
            }
            auto *apply = button(*profile, "Apply IRC profile",
                                 onServer(source, [this, fields, consent](std::size_t index) {
                if (pendingSaveRequest || !addressesReviewed())
                    return;
                auto &network = model.servers.at(index);
                const auto scope = profilePublicationScope(model, network);
                if (scope.empty() || (!consent->empty() && *consent != scope &&
                                      *consent != "-" + scope)) {
                    setFeedback("The network changed. Review the publication setting again.");
                    return;
                }
                for (const auto &[key, value] : *fields)
                    if (value.size() > 450 || !validProfileField(key, value)) {
                        setFeedback("Check the display name, HTTPS avatar URL, hex color, and "
                                    "time zone before applying.");
                        return;
                    }
                network.profile = *fields;
                network.profileConsent = *consent;
                save();
            }));
            apply->setEnabled(!scope.empty());
            if (scope.empty())
                label(*profile, "Connect the network to review its publication scope.");
        };
        if (!server.sojuParent.empty()) {
            label(*profiles,
                  "Managed by soju account: " + std::string(networkParentCaption(server)));
            label(*profiles, "Proxy, TLS and certificate trust for BlastIRC’s connection to Soju "
                             "are inherited from the account profile.");
            toggle(*profiles, "Attach this network locally", server.sojuEnabled,
                   [this, name = server.name](bool enabled) {
                       model.actions.push_back({"soju-set-enabled", name, enabled ? "1" : "0", {}});
                   });
            button(*profiles, "Manage soju account",
                   [this, parent = server.sojuParent] { open("manage-soju:" + parent); });
            label(*profiles, "Disabling local attachment does not delete or disconnect the "
                             "remote upstream network. Saved local conversations are retained.");
            addProfile();
            return;
        }
        auto found = std::find_if(model.identities.begin(), model.identities.end(),
                                  [&](const auto &id) { return id.name == server.identity; });
        const std::size_t ii = std::size_t(found - model.identities.begin());
        auto *endpoint =
            section("networks.endpoint",
                    server.sojuAccount ? "BlastIRC → Soju connection" : "Address & connection");
        if (!server.sojuAccount) {
            auto *profileName = text(*endpoint, "Network name", server.name, {});
            profileName->setOnChange(onServer(
                source, [this, source, profileName](std::size_t si, const std::string &value) {
                    const auto &server = model.servers[si];
                    if (value != server.name && networkIsLive(server)) {
                        profileName->setInvalid(true);
                        invalidFields.insert(profileName);
                        setFeedback("Disconnect this network before renaming it, or edit its "
                                    "display alias instead.");
                        return;
                    }
                    const bool unique =
                        !value.empty() && std::none_of(model.servers.begin(), model.servers.end(),
                                                       [&](const auto &entry) {
                                                           return &entry != &model.servers[si] &&
                                                                  entry.name == value;
                                                       });
                    profileName->setInvalid(!unique);
                    if (!unique) {
                        invalidFields.insert(profileName);
                        return;
                    }
                    invalidFields.erase(profileName);
                    if (value == server.name)
                        return;
                    if (auto draft = pendingAddresses.extract(*source); !draft.empty()) {
                        draft.key() = value;
                        pendingAddresses.insert(std::move(draft));
                    }
                    auto &notifications = model.settings.notifications;
                    if (auto rule = notifications.networks.extract(*source); !rule.empty()) {
                        rule.key() = value;
                        notifications.networks.insert(std::move(rule));
                    }
                    for (auto &rule : notifications.rules)
                        if (rule.network == *source)
                            rule.network = value;
                    model.servers.at(si).name = value;
                    *source = value;
                    if (networkPicker) {
                        networkPicker->setOptions(networkLabels());
                        networkPicker->setSelectedIndexSilently(si);
                    }
                    updateIdentityScope();
                }));
            profileName->setOnFocusLoss([this, source, previous = server.name]() mutable {
                if (previous == *source)
                    return;
                const auto old = std::exchange(previous, *source);
                // Saved conversations keep the old network key. Keep their rules too.
                auto &rules = model.settings.foolRules;
                // Preserve distinct spellings before the new key has a negotiated CASEMAPPING.
                const auto count = rules.size();
                for (std::size_t i = 0; i < count; ++i)
                    if (const auto &rule = rules[i];
                        rule.server == old &&
                        std::ranges::none_of(rules, [&](const auto &candidate) {
                            return candidate.server == *source &&
                                   irc::casefoldEqual(candidate.nick, rule.nick, "ascii");
                        }))
                        rules.push_back({rule.nick, *source, rule.display});
                if (rules.size() != count && mode == "settings" && tab == Tab::Chat)
                    refreshFoolRuleList();
            });
        }
        text(*endpoint, server.sojuAccount ? "Account alias" : "Display alias", server.alias,
             onServer(source, [this](std::size_t si, const std::string &value) {
                 model.servers.at(si).alias = value;
             }));
        text(*endpoint, "Avatar image path", server.avatar,
             onServer(source, [this](std::size_t si, const std::string &value) {
                 model.servers.at(si).avatar = value;
             }));
        label(*endpoint, server.sojuAccount
                             ? "Account alias changes its display name, not its stable profile key "
                               "or saved conversations."
                             : "The alias is the display name. The network name identifies saved "
                               "conversations. Choose a local image for the server rail.");
        const auto draft = pendingAddresses.find(server.name);
        auto *host = text(*endpoint, "Server address",
                          draft == pendingAddresses.end() ? server.host : draft->second, {});
        auto *review = button(*endpoint, "Review address change…", {});
        const auto updateReview = [this, host, review](const ServerConfig &selected) {
            const auto pending = pendingAddresses.find(selected.name);
            const bool needsReview = pending != pendingAddresses.end();
            host->setInvalid(needsReview);
            setShown(*review, needsReview);
            review->setEnabled(needsReview && !pending->second.empty() &&
                               pending->second.size() <= 253 &&
                               std::none_of(pending->second.begin(), pending->second.end(),
                                            [](unsigned char c) { return c <= 32 || c == 127; }));
        };
        updateReview(server);
        host->setOnChange(
            onServer(source, [this, updateReview](std::size_t si, const std::string &value) {
                auto &selected = model.servers[si];
                if (value != selected.host && hasEndpointCredentials(selected))
                    pendingAddresses.insert_or_assign(selected.name, value);
                else {
                    pendingAddresses.erase(selected.name);
                    if (selected.host != value)
                        selected.trustedCertificate.reset();
                    selected.host = value;
                }
                updateReview(selected);
                updateCertificateControls(&selected);
            }));
        review->setOnClick(onServer(source, [this, source, updateReview](std::size_t si) {
            const auto &selected = model.servers[si];
            const auto pending = pendingAddresses.find(selected.name);
            if (pending == pendingAddresses.end() || pending->second.empty())
                return;
            confirm("change-server-address", "Reuse credentials at the new address?",
                    "Change the server address from “" + selected.host + "” to “" +
                        pending->second +
                        "”? This network may send its saved credentials to the new address.",
                    "Reuse credentials",
                    onServer(source, [this, source, updateReview, old = selected.host,
                                      next = pending->second](std::size_t si) {
                        auto &server = model.servers[si];
                        const auto draft = pendingAddresses.find(server.name);
                        if (draft == pendingAddresses.end() || draft->second != next ||
                            server.host != old)
                            return;
                        server.trustedCertificate.reset();
                        server.host = std::move(draft->second);
                        pendingAddresses.erase(draft);
                        if (displayedServer == source)
                            updateReview(server);
                        updateCertificateControls(&server);
                        setFeedback("");
                    }));
        }));
        auto *port = text(*endpoint, "Port (1–65535)", std::to_string(server.port), {});
        certificatePort = port;
        port->setOnChange(onServer(source, [this, port](std::size_t si, const std::string &value) {
            int number = 0;
            const auto result = std::from_chars(value.data(), value.data() + value.size(), number);
            const bool valid = result.ec == std::errc{} &&
                               result.ptr == value.data() + value.size() && number >= 1 &&
                               number <= 65535;
            port->setInvalid(!valid);
            if (valid) {
                invalidFields.erase(port);
                auto &selected = model.servers[si];
                if (selected.port != number)
                    selected.trustedCertificate.reset();
                selected.port = number;
            } else
                invalidFields.insert(port);
            updateCertificateControls(&model.servers[si]);
        }));
        auto *tlsWarning =
            label(*endpoint, "Plaintext exposes messages and credentials, including the SASL "
                             "password, to anyone who can observe the connection.");
        tlsWarning->setColor(colorSpecFromRole(ColorRole::Error));
        setShown(*tlsWarning, !server.tls);
        toggle(*endpoint, "TLS (recommended)", server.tls,
               onServer(source, [this, port, tlsWarning](std::size_t si, bool value) {
                   auto &selected = model.servers.at(si);
                   if (selected.tls != value)
                       selected.trustedCertificate.reset();
                   selected.tls = value;
                   if (value && selected.port == 6667) {
                       selected.port = 6697;
                       port->setValue("6697");
                       port->setInvalid(false);
                       invalidFields.erase(port);
                   }
                   setShown(*tlsWarning, !value);
                   updateCertificateControls(&selected);
               }));
        auto trust = column(6);
        certificateTrust = trust.get();
        label(*trust, "Saved certificate trust (SHA-256)");
        certificateFingerprint = label(*trust, "");
        button(*trust, "Clear saved certificate trust", onServer(source, [this](std::size_t si) {
            auto &selected = model.servers[si];
            selected.trustedCertificate.reset();
            updateCertificateControls(&selected);
        }));
        label(*trust, "Save to remove this trust from your configuration.");
        endpoint->addChild(std::move(trust));
        updateCertificateControls(&server);
        if (!server.sojuAccount) {
            serverPasswordField(*endpoint, source, "Server password (this network only)", server);
            label(*endpoint, "This network-only password is separate from shared identity "
                             "credentials and is stored in the system keyring.");
        }
        auto *proxy = section("networks.proxy", "Proxy");
        proxyForm(*proxy, server.proxy, onServer(source, [this](std::size_t si, const auto &value) {
                      model.servers[si].proxy = value;
                  }));
        label(*proxy, "Saving a changed proxy disconnects the network. Save and connect to "
                      "switch routes now.");
        auto *credentials = section("networks.authentication", "Authentication");
        if (!server.sojuAccount) {
            select(
                *credentials, "Authentication method", {"None", "PLAIN", "EXTERNAL"},
                server.sasl.empty() ? "None" : server.sasl,
                onServer(source, [this](std::size_t si, std::size_t index, std::string_view value) {
                    model.servers.at(si).sasl = index == 0 ? "" : std::string(value);
                }));
            label(*credentials, "PLAIN uses the selected identity’s password. Use TLS to keep "
                                "it private. EXTERNAL requires TLS and uses the identity’s "
                                "certificate and private key.");
        }
        auto *identity = section("networks.identity", "Shared identity");
        networkIdentityPicker =
            select(*identity, "Shared identity profile", identityNames(), server.identity,
                   onServer(source, [this](std::size_t si, std::size_t index, std::string_view) {
                       if (index < model.identities.size()) {
                           model.servers.at(si).identity = model.identities[index].name;
                           rebuildPage();
                       }
                   }));
        if (found != model.identities.end()) {
            identityScope = label(*identity, "");
            identityScopes.emplace_back(identityScope, ii);
            if (server.sojuAccount) {
                sharedIdentityText(*identity, "Account username", ii, &Identity::username);
                auto *password = sharedIdentityText(*identity, "Account password", ii,
                                                    &Identity::password, true);
                auto *controlPass = serverPasswordField(
                    *identity, source, "Control connection PASS (management only)", server);
                auto *authHelp = label(*identity, "");
                const auto updateAuth = [password, controlPass, authHelp](std::string_view auth) {
                    password->setEnabled(auth == "PLAIN");
                    setShown(*controlPass->parent(), auth.empty());
                    authHelp->setText(
                        auth == "PLAIN"
                            ? "Use TLS to keep the SASL password private in transit. Account "
                              "passwords are stored in the system keyring."
                        : auth == "EXTERNAL"
                            ? "EXTERNAL requires TLS. Set the selected identity’s client "
                              "certificate and private key using Edit identity."
                            : "Management only: no SASL authentication. Control connection PASS "
                              "does not attach managed networks; choose PLAIN or EXTERNAL to "
                              "attach them.");
                };
                auto *auth = select(
                    *credentials, "Authentication method",
                    {"Password (SASL PLAIN)", "Client certificate (EXTERNAL)",
                     "Management only (no SASL)"},
                    {},
                    onServer(source, [this, controlPass, updateAuth](
                                         std::size_t si, std::size_t index, std::string_view) {
                        auto &selected = model.servers.at(si);
                        selected.sasl = index == 0 ? "PLAIN" : index == 1 ? "EXTERNAL" : "";
                        if (!selected.sasl.empty()) {
                            selected.password.clear();
                            selected.passwordRef.clear();
                            controlPass->setValue("");
                        }
                        updateAuth(selected.sasl);
                    }));
                if (server.sasl.empty() || server.sasl == "PLAIN" || server.sasl == "EXTERNAL")
                    auth->setSelectedIndexSilently(server.sasl == "PLAIN"      ? 0
                                                   : server.sasl == "EXTERNAL" ? 1
                                                                               : 2);
                updateAuth(server.sasl);
                label(*identity, "These credentials belong to the selected shared identity and "
                                 "affect every profile listed above. Save and reconnect to apply "
                                 "account or authentication changes.");
            }
            label(*identity, server.sojuAccount
                                 ? "Edit nickname, client certificate and private key in "
                                   "Identities."
                                 : "Nickname, username and authentication credentials are "
                                   "shared by every network listed above. Edit them in "
                                   "Identities.");
            button(*identity, "Edit identity", [this, ii] {
                const bool different = identityIndex != ii;
                identityIndex = ii;
                chooseTab(Tab::Identities);
                if (different)
                    rebuildPage(false);
                focusFirst();
            });
        } else {
            label(*identity, "This identity is unavailable. Choose an existing profile before "
                             "connecting.")
                ->setColor(colorSpecFromRole(ColorRole::Error));
        }
        auto *startup = section("networks.channels", "Channels & bouncer");
        text(*startup, "Auto-join channels", joined(server.channels),
             onServer(source, [this](std::size_t si, const std::string &value) {
                 model.servers.at(si).channels = words(value);
             }));
        label(*startup, "Comma-separated, e.g. #linux, #friends");
        select(*startup, "Bouncer", {"none", "soju", "znc"}, server.bouncer,
               onServer(source, [this](std::size_t si, std::size_t, std::string_view value) {
                   model.servers.at(si).bouncer = value;
               }));
        if (server.sojuAccount) {
            toggle(*startup, "Connect automatically", server.sojuEnabled,
                   onServer(source, [this](std::size_t si, bool enabled) {
                       model.servers.at(si).sojuEnabled = enabled;
                   }));
            label(*startup, "Connect this account and its enabled managed networks at startup. "
                            "Save to keep this setting; reconnect to apply account changes now.");
            text(*startup, "Trusted soju file-host hostname (optional)", server.sojuTrustedFileHost,
                 onServer(source, [this](std::size_t si, const std::string &value) {
                     model.servers.at(si).sojuTrustedFileHost = value;
                 }));
            label(*startup,
                  "FILEHOST sends this account's actual username and password to the upload host. "
                  "Trusting another hostname grants it those credentials. A configured password "
                  "is required, including with EXTERNAL authentication.");
        } else if (server.bouncer.starts_with("soju")) {
            button(
                *startup, "Convert to soju account", onServer(source, [this, source](std::size_t) {
                    confirm("convert-soju", "Convert profile to soju account?",
                            "Use this exact endpoint and shared identity as the account control "
                            "session? "
                            "Existing local conversation history and profile key are retained. A "
                            "legacy "
                            "username suffix is not treated as a remote network ID.",
                            "Convert account", onServer(source, [this](std::size_t si) {
                                auto &entry = model.servers.at(si);
                                const auto identity =
                                    std::find_if(model.identities.begin(), model.identities.end(),
                                                 [&](const auto &profile) {
                                                     return profile.name == entry.identity;
                                                 });
                                if (identity == model.identities.end() ||
                                    identity->username.find('/') != std::string::npos) {
                                    setFeedback(
                                        "Choose a base-account identity with no /network selector "
                                        "before conversion. Create a separate identity rather than "
                                        "changing credentials shared by other profiles.");
                                    return;
                                }
                                entry.sojuAccount = true;
                                entry.bouncer = "soju";
                                rebuildPage();
                            }));
                }));
            sojuAssociation(server.name, *startup);
        }
        {
            auto *actionSection = section("networks.actions", "Actions");
            auto *actions = row(*actionSection);
            connectButton = button(*actions, "Save and connect",
                                   onServer(source, [this](std::size_t si) { connect(si); }),
                                   ButtonVariant::Primary);
            label(*actionSection, "Save and connect saves first; a save error keeps the current "
                                  "connection unchanged, and appearance changes never reconnect.");
            button(*actions, "Disconnect", onServer(source, [this](std::size_t si) {
                model.actions.push_back(
                    {"disconnect", model.servers.at(si).name + "/*server*", {}, {}});
            }));
            button(*actions, server.sojuAccount ? "Remove local soju account…" : "Remove network…",
                   onServer(
                       source,
                       [this, source](std::size_t si) {
                           const std::string name(networkCaption(model.servers.at(si)));
                           confirm(
                               "remove-network", "Remove network?",
                               "Remove '" + name +
                                   "' from saved networks and disconnect it? This removes local "
                                   "configuration only, not remote networks. Saved history, drafts "
                                   "and recovery are kept.",
                               "Remove network", onServer(source, [this](std::size_t si) {
                                   pendingAddresses.erase(model.servers[si].name);
                                   if (model.servers[si].sojuAccount) {
                                       model.actions.push_back(
                                           {"soju-remove-account", model.servers[si].name, {}, {}});
                                   } else {
                                       model.actions.push_back(
                                           {"disconnect",
                                            model.servers[si].name + "/*server*",
                                            {},
                                            {}});
                                       model.servers.erase(model.servers.begin() + si);
                                   }
                                   serverIndex = 0;
                                   rebuildPage();
                               }));
                       }),
                   ButtonVariant::Destructive);
        }
        addProfile();
        if (server.sojuAccount)
            sojuManagement(server.name);
    }

    void identities() {
        auto *profiles = section("identities.saved", "Saved identities");
        if (!model.identities.empty()) {
            identityIndex = std::min(identityIndex, model.identities.size() - 1);
            identityPicker =
                select(*profiles, "Profile", identityNames(), model.identities[identityIndex].name,
                       [this](std::size_t index, std::string_view) {
                           if (index < model.identities.size()) {
                               identityIndex = index;
                               rebuildPage();
                           }
                       });
        }
        button(*profiles, "Add identity", [this] {
            addIdentity();
            rebuildPage();
        });
        if (model.identities.empty()) {
            label(*profiles, "No identity profiles saved.");
            return;
        }
        const std::size_t ii = identityIndex;
        const auto &identity = model.identities[ii];
        identityScope = label(*profiles, "");
        identityScopes.emplace_back(identityScope, ii);
        label(*profiles, "Identity changes affect every network listed above; network-only "
                         "server passwords stay in Networks.");
        auto *details = section("identities.profile", "Profile");
        auto *profileName = text(*details, "Profile name", identity.name, {});
        profileName->setOnChange([this, ii, profileName](const std::string &value) {
            auto &identity = model.identities.at(ii);
            const bool unique = !value.empty() &&
                                std::none_of(model.identities.begin(), model.identities.end(),
                                             [&](const auto &entry) {
                                                 return &entry != &identity && entry.name == value;
                                             });
            profileName->setInvalid(!unique);
            if (!unique) {
                invalidFields.insert(profileName);
                return;
            }
            invalidFields.erase(profileName);
            if (value == identity.name)
                return;
            for (auto &server : model.servers)
                if (server.identity == identity.name)
                    server.identity = value;
            identity.name = value;
            identityPicker->setOptions(identityNames());
            identityPicker->setSelectedIndexSilently(ii);
            if (networkIdentityPicker && serverIndex < model.servers.size()) {
                networkIdentityPicker->setOptions(identityNames());
                const auto &selected = model.servers[serverIndex].identity;
                const auto names = identityNames();
                const auto found = std::find(names.begin(), names.end(), selected);
                if (found != names.end())
                    networkIdentityPicker->setSelectedIndexSilently(
                        std::size_t(found - names.begin()));
            }
            updateIdentityScope();
        });
        identityFields(*details, ii);
        auto *remove = button(
            *details, "Remove identity…",
            [this, ii] {
                const std::string name = model.identities.at(ii).name;
                confirm("remove-identity", "Remove identity?",
                        "Remove '" + name +
                            "'? Networks using it will use the first remaining identity.",
                        "Remove identity", [this, ii] {
                            if (ii >= model.identities.size() || model.identities.size() <= 1)
                                return;
                            const std::string name = model.identities[ii].name;
                            model.identities.erase(model.identities.begin() + ii);
                            for (auto &server : model.servers)
                                if (server.identity == name)
                                    server.identity = model.identities.front().name;
                            identityIndex = 0;
                            chooseTab(Tab::Servers);
                            rebuildPage(false);
                            chooseTab(Tab::Identities);
                            rebuildPage();
                        });
            },
            ButtonVariant::Destructive);
        remove->setEnabled(model.identities.size() > 1);
    }

    void save(std::string network = {}, bool closeOnSuccess = false) {
        if (pendingSaveRequest)
            return;
        execute("persist");
        pendingSaveRequest = ++model.settingsSaveRequest;
        closeAfterSave = closeOnSuccess;
        saveFeedbackActive = true;
        model.actions.push_back({network.empty() ? "save" : "save-connect",
                                 {},
                                 std::move(network),
                                 {},
                                 pendingSaveRequest});
        setFeedback("");
        if (saveButton)
            saveButton->setEnabled(false);
        if (connectButton)
            connectButton->setEnabled(false);
    }

    void saveSettings() {
        if (pendingSaveRequest)
            return;
        if (!addressesReviewed())
            return;
        if (!invalidFields.empty()) {
            for (const auto &metric : metrics) {
                if (metric.kind != MetricKind::Input ||
                    !invalidFields.contains(static_cast<Input *>(metric.node)))
                    continue;
                const auto target =
                    std::ranges::find(searchTargets, metric.node, &SearchTarget::node);
                if (target == searchTargets.end()) {
                    setFeedback("Correct the nickname color before saving.");
                    revealSetting(Tab::Chat, "chat.colors", metric.node);
                } else {
                    setFeedback("Correct “" + target->label + "” before saving.");
                    revealSetting(target->category, target->section, metric.node);
                }
                return;
            }
            setFeedback("Correct the highlighted fields before saving.");
            return;
        }
        for (std::size_t i = 0; i < model.servers.size(); ++i)
            if (auto error = validateServerProfile(model, i); !error.empty()) {
                setFeedback(std::string(networkCaption(model.servers[i])) + ": " + error);
                return;
            }
        for (std::size_t i = 0; i < model.identities.size(); ++i)
            if (auto error = validateIdentityProfile(model, i); !error.empty()) {
                setFeedback(model.identities[i].name + ": " + error);
                return;
            }
        save();
    }

    static bool safeToken(std::string_view value) {
        return !value.empty() && value.front() != ':' &&
               value.find_first_of(" \t\r\n,") == value.npos && value.find('\0') == value.npos;
    }

    static const Nick *currentMember(const Model &model, std::string_view buffer,
                                     std::string_view nick) {
        const auto source = model.buffers.find(std::string(buffer));
        if (source == model.buffers.end())
            return nullptr;
        const auto runtime = model.networks.find(source->second.server);
        if (runtime == model.networks.end())
            return nullptr;
        const auto folded = irc::casefold(nick, runtime->second.caseMapping);
        for (const auto &member : source->second.nicks)
            if (irc::casefold(member.name, runtime->second.caseMapping) == folded)
                return &member;
        return nullptr;
    }

    bool moderationTargetCurrent() const {
        const auto *member = currentMember(model, moderationBuffer, moderationNick);
        return member && member->account == moderationAccount &&
               member->arrived == moderationArrived;
    }

    const Buffer *liveToolsSource() const {
        const auto &state = model.channelTools;
        if (!state.open || state.buffer != toolsBuffer || state.server != toolsServer ||
            state.sessionGeneration != toolsGeneration)
            return nullptr;
        const auto source = model.buffers.find(toolsBuffer);
        const auto network = model.networks.find(toolsServer);
        if (source == model.buffers.end() || source->second.server != toolsServer ||
            source->second.kind != "channel" || !source->second.joined ||
            network == model.networks.end() || network->second.state != "Ready" ||
            network->second.sessionGeneration != toolsGeneration)
            return nullptr;
        return &source->second;
    }

    bool toolsCommand(std::string command, bool moderator = true) {
        if (!liveToolsSource() ||
            (moderator && !Dialogs::moderationAllowed(model, toolsBuffer,
                                                      model.networks.at(toolsServer).nick))) {
            setFeedback("This source is unavailable or your operator privilege has changed.");
            return false;
        }
        model.actions.push_back({"command", toolsBuffer, std::move(command), {}});
        return true;
    }

    void confirmChannelMask(size_t index, std::string mask, bool remove) {
        const auto *source = liveToolsSource();
        const auto &kind = channelListKinds[index];
        const char mode = source ? channelListMode(model.networks.at(toolsServer), kind.key) : '\0';
        if (!source || !safeToken(mask) || !mode ||
            !Dialogs::moderationAllowed(model, toolsBuffer, model.networks.at(toolsServer).nick)) {
            setFeedback("Enter one explicit mask and use a live channel with operator privilege.");
            return;
        }
        const auto buffer = toolsBuffer, server = toolsServer;
        const auto generation = toolsGeneration;
        const auto listName = settingsSearchKey(kind.name);
        const auto item = listName.substr(0, listName.size() - 1);
        const auto verb = std::string(remove ? "Remove " : "Add ") + item;
        const auto message =
            source->target + "\nExact mask: " + mask + "\nThe server decides whether this is allowed.";
        confirm(
            "channel-mask", verb + "?", message, verb,
            [this, buffer, server, generation, index, mode, mask = std::move(mask), remove] {
                if (toolsBuffer != buffer || toolsServer != server ||
                    toolsGeneration != generation || !liveToolsSource() ||
                    channelListMode(model.networks.at(server), channelListKinds[index].key) != mode ||
                    !Dialogs::moderationAllowed(model, buffer, model.networks.at(server).nick)) {
                    setFeedback("The channel list or your operator privilege is no longer current.");
                    return;
                }
                const auto &list = model.channelTools.lists[index];
                if (list.loading || (remove && (!list.known || !list.error.empty() ||
                                              std::ranges::find(list.entries, mask, &ChannelMask::mask) ==
                                                  list.entries.end()))) {
                    setFeedback("The selected mask is no longer current.");
                    return;
                }
                model.actions.push_back({remove ? "channel-list-remove" : "channel-list-add",
                                         buffer, mask, {channelListKinds[index].key, mode},
                                         generation});
            });
    }

    void buildChannelDirectory() {
        const auto &state = model.channelDirectory;
        label(*page, std::string(serverDisplayName(model, state.server)), true);
        const auto filter = [this](std::string &field) {
            return [this, &field](const std::string &value) {
                field = value;
                filterChannelDirectory();
            };
        };
        text(*page, "Channel name contains", directoryNameFilter, filter(directoryNameFilter));
        text(*page, "Topic contains", directoryTopicFilter, filter(directoryTopicFilter));
        text(*page, "Minimum users", directoryUsersFilter, filter(directoryUsersFilter));
        directoryStatus = label(*page, "");
        directorySelection =
            select(*page, "Matching channels", {}, "", [this](size_t index, std::string_view) {
                directorySelected = directoryOffset + index;
                updateDirectorySelection();
            });
        directoryTopic = label(*page, "");
        auto *navigation = row(*page, false);
        directoryPrevious = button(*navigation, "Previous page", [this] {
            if (directoryOffset >= directoryPageSize) {
                directoryOffset -= directoryPageSize;
                renderDirectoryPage();
            }
        });
        directoryNext = button(*navigation, "Next page", [this] {
            if (directoryOffset + directoryPageSize < directoryMatches.size()) {
                directoryOffset += directoryPageSize;
                renderDirectoryPage();
            }
        });
        directoryJoin = button(*page, "Join selected channel", [this] {
            if (directoryLive && directorySelected < directoryMatches.size())
                model.actions.push_back({"channel-directory-join", directoryRendered.server,
                                         directoryRendered.entries->at(
                                             directoryMatches[directorySelected]).name,
                                         directoryRendered.request});
        });
        directoryRefresh = button(*page, "Refresh directory", [this] {
            if (directoryLive && !directoryRendered.loading)
                model.actions.push_back({"channel-directory-refresh", directoryRendered.server, {},
                                         directoryRendered.request});
        });
        directoryRendered = {};
        updateChannelDirectory();
    }

    void updateChannelDirectory() {
        const auto &state = model.channelDirectory;
        const auto network = model.networks.find(state.server);
        const bool live = network != model.networks.end() && network->second.state == "Ready" &&
                          network->second.sessionGeneration == state.sessionGeneration;
        if (directoryRendered.request != state.request ||
            directoryRendered.entries != state.entries || directoryRendered.error != state.error ||
            directoryRendered.loading != state.loading || directoryLive != live) {
            directoryRendered = state;
            directoryLive = live;
            filterChannelDirectory();
        }
    }

    void filterChannelDirectory() {
        directoryOffset = 0;
        directoryMatches.clear();
        unsigned minimum = 0;
        const auto &input = directoryUsersFilter;
        const auto [end, error] = std::from_chars(input.data(), input.data() + input.size(), minimum);
        if (!input.empty() && (error != std::errc{} || end != input.data() + input.size())) {
            renderDirectoryPage("Minimum users must be a non-negative number.");
            return;
        }
        const auto contains = [](std::string_view field, std::string_view query) {
            return query.empty() ||
                   std::search(field.begin(), field.end(), query.begin(), query.end(),
                               [](unsigned char a, unsigned char b) {
                                   return std::tolower(a) == std::tolower(b);
                               }) != field.end();
        };
        if (const auto &entries = directoryRendered.entries)
            for (size_t i = 0; i < entries->size(); ++i) {
                const auto &entry = (*entries)[i];
                if (entry.users >= minimum && contains(entry.name, directoryNameFilter) &&
                    contains(entry.topic, directoryTopicFilter))
                    directoryMatches.push_back(i);
            }
        renderDirectoryPage();
    }

    void renderDirectoryPage(const std::string &filterError = {}) {
        const auto end = std::min(directoryMatches.size(), directoryOffset + directoryPageSize);
        std::vector<std::string> options;
        options.reserve(end - directoryOffset);
        for (size_t i = directoryOffset; i < end; ++i) {
            const auto &entry = (*directoryRendered.entries)[directoryMatches[i]];
            options.push_back(entry.name + " · " + std::to_string(entry.users) + " users");
        }
        const bool matches = !options.empty();
        directorySelection->setOptions(std::move(options));
        directorySelection->clearSelection();
        directorySelection->setEnabled(matches);
        directorySelected = size_t(-1);
        updateDirectorySelection();
        directoryRefresh->setEnabled(directoryLive && !directoryRendered.loading);
        directoryPrevious->setEnabled(directoryOffset >= directoryPageSize);
        directoryNext->setEnabled(end < directoryMatches.size());
        const auto &state = directoryRendered;
        const auto count = state.entries ? state.entries->size() : 0;
        auto status = state.loading ? std::string("Loading channel directory…")
                      : !state.error.empty() ? state.error
                      : !filterError.empty() ? filterError
                      : matches ? std::to_string(directoryOffset + 1) + "–" +
                                      std::to_string(end) + " of " +
                                      std::to_string(directoryMatches.size()) + " matches"
                      : count ? "No matching channels" : "No channels returned";
        if (state.truncated)
            status += " · Results limited to the first " + std::to_string(channelDirectoryLimit) +
                      " LIST rows";
        directoryStatus->setText(status);
    }

    void updateDirectorySelection() {
        const bool selected = directorySelected < directoryMatches.size();
        directoryTopic->setText(selected ? (*directoryRendered.entries)[
                                               directoryMatches[directorySelected]].topic
                                         : "");
        directoryJoin->setEnabled(directoryLive && selected);
    }

    void buildChannelTools() {
        toolsIdentity = label(*page, "", true);
        toolsStatus = label(*page, "");
        text(*page, "Operator service", serviceNick,
             [this](const std::string &value) { serviceNick = value; });
        label(*page, "Uses the ChanServ-compatible OP convention; this requests permission, "
                     "it does not grant operator status.");
        requestOperator = button(*page, "Request operator", [this] {
            const auto *source = liveToolsSource();
            if (!source || !safeToken(serviceNick) ||
                !channelStatusSupported(model.networks.at(toolsServer), 'o')) {
                setFeedback("Use a live joined channel and one compatible service nickname.");
                return;
            }
            if (toolsCommand("/requestop " + source->target + " " + serviceNick, false))
                setFeedback("Operator request queued; wait for server-reported privilege.", false);
        });
        modesStatus = label(*page, "");
        static constexpr const char *captions[] = {"Invite only (+i)", "Moderated (+m)",
                                                   "No external messages (+n)", "Topic lock (+t)"};
        for (std::size_t i = 0; i < modeToggles.size(); ++i) {
            const char mode = "imnt"[i];
            modeToggles[i] = toggle(*page, captions[i], false, [this, mode, i](bool) {
                const auto &state = model.channelTools;
                const bool enabled = state.modesKnown && state.modes.contains(mode);
                modeToggles[i]->setCheckedImmediate(enabled);
                const auto *source = liveToolsSource();
                if (!source || !state.modesKnown || state.modesLoading ||
                    channelModeGroup(model.networks.at(toolsServer), mode) != 3)
                    return;
                toolsCommand("/mode " + source->target + (enabled ? " -" : " +") + mode);
            });
        }
        button(*page, "Edit topic", [this] {
            const auto *source = liveToolsSource();
            if (!source) {
                setFeedback("Join this channel before editing its topic.");
                return;
            }
            topicBuffer = toolsBuffer;
            editedTopic = source->topic;
            beginPanel("topic", "Channel topic", false);
            rebuildPage();
        });
        for (size_t i = 0; i < toolsLists.size(); ++i) {
            auto &controls = toolsLists[i];
            controls = {};
            const auto &kind = channelListKinds[i];
            const auto name = settingsSearchKey(kind.name);
            const auto item = name.substr(0, name.size() - 1);
            auto group = column();
            controls.group = group.get();
            label(*group, kind.name, true);
            controls.status = label(*group, "");
            controls.refresh = button(*group, "Refresh " + name, [this, i] {
                if (!liveToolsSource())
                    return;
                const auto key = channelListKinds[i].key;
                const auto mode = channelListMode(model.networks.at(toolsServer), key);
                if (mode)
                    model.actions.push_back({"channel-list-refresh", toolsBuffer, {},
                                             {key, mode}, toolsGeneration});
            });
            controls.selection =
                select(*group, "Server " + item + " list", {}, "",
                       [this, i](size_t index, std::string_view) {
                           auto &list = toolsLists[i];
                           list.selected = index < list.entries.size() ? list.entries[index].mask : "";
                           toolsRenderedRevision = ~std::uint64_t{};
                       });
            text(*group, item + " mask", controls.mask,
                 [this, i](const std::string &mask) { toolsLists[i].mask = mask; });
            controls.add = button(*group, "Add " + item + "…", [this, i] {
                confirmChannelMask(i, toolsLists[i].mask, false);
            });
            controls.remove = button(*group, "Remove selected " + item + "…", [this, i] {
                confirmChannelMask(i, toolsLists[i].selected, true);
            });
            page->addChild(std::move(group));
        }
        toolsRevision = ~std::uint64_t{};
        toolsRenderedRevision = ~std::uint64_t{};
        updateChannelTools();
    }

    void updateChannelTools() {
        if (!toolsIdentity)
            return;
        const auto *source = liveToolsSource();
        const auto runtime = model.networks.find(toolsServer);
        const Network *network = runtime == model.networks.end() ? nullptr : &runtime->second;
        const auto &state = model.channelTools;
        const Nick *self = nullptr;
        if (source && network) {
            if (toolsLookupNick != network->nick || toolsLookupMapping != network->caseMapping ||
                source->nicks.size() != toolsMemberNames.size() ||
                !std::equal(source->nicks.begin(), source->nicks.end(), toolsMemberNames.begin(),
                            [](const Nick &member, const std::string &name) {
                                return member.name == name;
                            })) {
                toolsLookupNick = network->nick;
                toolsLookupMapping = network->caseMapping;
                toolsMemberNames.clear();
                toolsMemberNames.reserve(source->nicks.size());
                toolsSelfIndex = std::size_t(-1);
                const auto own = irc::casefold(network->nick, network->caseMapping);
                for (const auto &member : source->nicks) {
                    if (irc::casefold(member.name, network->caseMapping) == own)
                        toolsSelfIndex = toolsMemberNames.size();
                    toolsMemberNames.push_back(member.name);
                }
            }
            if (toolsSelfIndex < source->nicks.size())
                self = &source->nicks[toolsSelfIndex];
        }
        const bool moderator =
            source && network && self && channelHasPrivilege(*network, *self, 'o');
        const std::string_view ownNick =
            network ? std::string_view(network->nick) : std::string_view{};
        const std::string_view ownPrefix =
            self ? std::string_view(self->prefix) : std::string_view{};
        const std::string_view support =
            network ? std::string_view(network->prefixModes) : std::string_view{};
        const std::string_view groups =
            network ? std::string_view(network->channelModeTypes) : std::string_view{};
        if (toolsRenderedRevision == state.revision && toolsRenderedLive == bool(source) &&
            toolsRenderedSelf == bool(self) && toolsRenderedNick == ownNick &&
            toolsRenderedPrefix == ownPrefix && toolsRenderedSupport == support &&
            toolsRenderedGroups == groups)
            return;
        toolsRenderedRevision = state.revision;
        toolsRenderedLive = bool(source);
        toolsRenderedSelf = bool(self);
        toolsRenderedNick = ownNick;
        toolsRenderedPrefix = ownPrefix;
        toolsRenderedSupport = support;
        toolsRenderedGroups = groups;
        toolsIdentity->setText(toolsTarget + " · " +
                               std::string(serverDisplayName(model, toolsServer)));
        toolsStatus->setText(!source ? "Not joined or disconnected"
                             : !self ? network->nick + " · membership/privilege unknown"
                                     : self->prefix + self->name +
                                           (moderator ? " · Operator" : " · Not an operator"));
        requestOperator->setEnabled(source && network && !network->nick.empty() &&
                                    channelStatusSupported(*network, 'o'));
        modesStatus->setText(!state.modesError.empty() ? state.modesError
                             : state.modesLoading      ? "Loading channel modes…"
                             : state.modesKnown        ? "Server-reported channel modes"
                                                       : "Channel modes unknown");
        for (std::size_t i = 0; i < modeToggles.size(); ++i) {
            const char mode = "imnt"[i];
            const bool supported = network && channelModeGroup(*network, mode) == 3;
            modeToggles[i]->parent()->setVisible(supported);
            modeToggles[i]->parent()->setParticipatesInLayout(supported);
            modeToggles[i]->setEnabled(moderator && supported && state.modesKnown &&
                                       !state.modesLoading);
            modeToggles[i]->setCheckedImmediate(state.modesKnown && state.modes.contains(mode));
        }
        for (size_t i = 0; i < toolsLists.size(); ++i) {
            const auto &kind = channelListKinds[i];
            auto &controls = toolsLists[i];
            const auto &list = state.lists[i];
            const bool supported = network && channelListMode(*network, kind.key);
            controls.group->setVisible(supported);
            controls.group->setParticipatesInLayout(supported);
            controls.group->setExcludeSubtreeFromTabOrder(!supported);
            if (toolsRevision != state.revision &&
                !std::ranges::equal(controls.entries, list.entries,
                                    [](const ChannelMask &a, const ChannelMask &b) {
                                        return a.mask == b.mask && a.setter == b.setter &&
                                               a.timestamp == b.timestamp;
                                    })) {
                // The native popup keeps its own row snapshot until dismissed.
                if (auto *popup = controls.selection->popupContext();
                    controls.selection->open() && popup)
                    popup->closeSelectDropdown();
                controls.entries = list.entries;
                std::vector<std::string> options;
                options.reserve(list.entries.size());
                for (const auto &entry : list.entries) {
                    std::string caption = entry.mask;
                    if (!entry.setter.empty())
                        caption += " · " + entry.setter;
                    if (entry.timestamp)
                        caption += " · " + std::to_string(entry.timestamp);
                    options.push_back(std::move(caption));
                }
                controls.selection->setOptions(std::move(options));
                const auto selected =
                    std::ranges::find(controls.entries, controls.selected, &ChannelMask::mask);
                if (selected != controls.entries.end())
                    controls.selection->setSelectedIndexSilently(
                        static_cast<size_t>(selected - controls.entries.begin()));
                else {
                    controls.selected.clear();
                    controls.selection->clearSelection();
                }
            }
            if (!supported)
                continue;
            const auto name = settingsSearchKey(kind.name);
            controls.status->setText(list.loading ? "Loading server list…"
                                     : !list.error.empty() ? list.error
                                     : !list.known ? "List unknown; refresh to query the server."
                                     : list.entries.empty() ? "No server " + name
                                     : std::to_string(list.entries.size()) + " server " + name);
            const bool known = list.known && list.error.empty() && !list.loading;
            controls.refresh->setEnabled(source && !list.loading);
            controls.add->setEnabled(moderator && !list.loading);
            controls.remove->setEnabled(moderator && known && !controls.selected.empty());
            controls.selection->setEnabled(source && known && !list.entries.empty());
        }
        toolsRevision = state.revision;
    }

    void reviewModeration() {
        const auto origin = model.buffers.find(moderationBuffer);
        if (origin == model.buffers.end() || origin->second.server != moderationServer ||
            !model.networks.contains(moderationServer) ||
            model.networks.at(moderationServer).sessionGeneration != moderationGeneration) {
            setFeedback("The original channel session is no longer current.");
            return;
        }
        if (!moderationTargetCurrent() ||
            !Dialogs::moderationAllowed(model, moderationBuffer, moderationNick)) {
            setFeedback("This member/source is unavailable or your operator privilege changed.");
            return;
        }
        const bool kick = moderationOperation == "kick" || moderationOperation == "kickban";
        if ((moderationOperation != "kick" && !safeToken(moderationMask)) ||
            kickReason.find_first_of("\r\n") != kickReason.npos ||
            kickReason.find('\0') != kickReason.npos) {
            setFeedback("Enter one explicit mask; masks and reasons cannot contain line breaks.");
            return;
        }
        const auto &source = model.buffers.at(moderationBuffer);
        const auto &network = model.networks.at(source.server);
        if ((moderationOperation == "ban" || moderationOperation == "kickban") &&
            channelModeGroup(network, 'b') != 0) {
            setFeedback("This server does not advertise a ban list.");
            return;
        }
        if ((moderationOperation == "quiet" || moderationOperation == "unquiet") &&
            (channelModeGroup(network, 'q') != 0 || channelStatusSupported(network, 'q'))) {
            setFeedback("This server does not advertise a quiet list.");
            return;
        }
        const auto buffer = moderationBuffer, target = moderationNick,
                   operation = moderationOperation, mask = moderationMask, reason = kickReason,
                   server = source.server;
        const auto generation = network.sessionGeneration;
        const auto account = moderationAccount;
        const auto arrived = moderationArrived;
        std::string message = source.target + "\nExact target: " + target;
        if (operation != "kick")
            message += "\nExact mask: " + mask;
        if (kick)
            message += "\nReason: " + (reason.empty() ? "(none)" : reason);
        if (operation == "kickban")
            message += "\nBan and kick sends two ordered requests, not an atomic operation. "
                       "The server may reject either request.";
        confirm(
            "moderation", "Confirm " + operation + "?", message, "Confirm",
            [this, buffer, target, operation, mask, reason, server, generation, kick, account,
             arrived] {
                const auto *member = currentMember(model, buffer, target);
                if (!member || member->account != account || member->arrived != arrived) {
                    setFeedback("The selected member left, rejoined, or changed identity.");
                    return;
                }
                if (!Dialogs::moderationAllowed(model, buffer, target) ||
                    model.buffers.at(buffer).server != server ||
                    model.networks.at(server).sessionGeneration != generation) {
                    setFeedback("The source/member or your operator privilege changed.");
                    return;
                }
                const auto &source = model.buffers.at(buffer);
                const auto &network = model.networks.at(server);
                if ((operation == "ban" || operation == "kickban") &&
                    channelModeGroup(network, 'b') != 0) {
                    setFeedback("This server no longer advertises a ban list.");
                    return;
                }
                if ((operation == "quiet" || operation == "unquiet") &&
                    (channelModeGroup(network, 'q') != 0 || channelStatusSupported(network, 'q'))) {
                    setFeedback("This server no longer advertises a quiet list.");
                    return;
                }
                model.actions.push_back({"command",
                                         buffer,
                                         "/" + operation + " " + source.target + " " +
                                             (operation == "kick"      ? target
                                              : operation == "kickban" ? target + " " + mask
                                                                       : mask) +
                                             (kick && !reason.empty() ? " " + reason : ""),
                                         {}});
                dismiss();
            });
    }

    void updateTopic() {
        const auto found = model.buffers.find(topicBuffer);
        if (found == model.buffers.end() || found->second.kind != "channel" ||
            !found->second.joined) {
            setFeedback("Join a channel before changing its topic.");
            return;
        }
        if (editedTopic.find_first_of("\r\n") != std::string::npos ||
            editedTopic.find('\0') != std::string::npos) {
            setFeedback("Topics cannot contain NUL or line breaks.");
            return;
        }
        model.actions.push_back(
            {"command", topicBuffer, "/topic " + found->second.target + " :" + editedTopic, {}});
        dismiss();
    }

    void search() {
        if (searchQuery.empty()) {
            setFeedback("Enter text to search for.");
            return;
        }
        if (searchBuffer.empty() || !model.buffers.contains(searchBuffer)) {
            setFeedback("Choose an existing conversation before searching.");
            return;
        }
        model.actions.push_back({"search", searchBuffer, searchQuery, {}});
        dismiss();
    }

    void submitCollection() {
        const auto &filters = mode == "global-search" ? globalSearchFilters : activityFilters;
        model.actions.push_back({mode, {}, filters.text, activityKind, 0,
                                 {{"server", filters.server}, {"target", filters.target},
                                  {"sender", filters.sender}}});
        dismiss();
    }

    void makeConfirmation() {
        auto background = std::make_unique<Box>();
        confirmPanel = background.get();
        confirmPanel->setDialogStyle();
        track(confirmPanel, MetricKind::Panel);
        confirmPanel->setClipChildren(true);
        confirmPanel->setZIndex(3);
        auto content = column(14);
        confirmChrome = content.get();
        padding(*content, 20);
        confirmTitle = label(*content, "", true);
        auto viewport = std::make_unique<ScrollView>();
        track(viewport.get(), MetricKind::Scroll);
        viewport->setFlexGrow(1);
        viewport->setFillWidth(true);
        viewport->setFillHeight(true);
        viewport->content()->setDirection(FlexDirection::Vertical);
        viewport->content()->setAlign(FlexAlign::Stretch);
        track(viewport->content(), MetricKind::Flex);
        confirmMessage = label(*viewport->content(), "");
        content->addChild(std::move(viewport));
        auto *actions = row(*content);
        confirmCancel = button(*actions, "Cancel", [this] { hideConfirmation(); });
        confirmAccept = button(
            *actions, "Confirm",
            [this] {
                if (confirmCurrent && !confirmCurrent()) {
                    hideConfirmation();
                    return;
                }
                auto accepted = std::move(confirmAction);
                hideConfirmation();
                if (accepted)
                    accepted();
            },
            ButtonVariant::Destructive);
        confirmPanel->addChild(std::move(content));
        confirmPanel->setVisible(false);
        owner.addChild(std::move(background));
    }

    void confirm(std::string name, std::string_view title, std::string_view message,
                 std::string_view accept, std::function<void()> callback,
                 std::function<bool()> current = {}) {
        if (mode.empty() && confirmation.empty() && dispatcher)
            returnFocus = dispatcher->captureTabFocus();
        confirmation = std::move(name);
        confirmAction = std::move(callback);
        confirmCurrent = std::move(current);
        confirmTitle->setText(title);
        confirmMessage->setText(message);
        confirmAccept->setText(accept);
        confirmReturnFocus = dispatcher ? dispatcher->focusedArea() : nullptr;
        if (panel)
            panel->setVisible(false);
        confirmPanel->setVisible(true);
        showOverlay();
        if (dispatcher)
            dispatcher->setFocus(confirmCancel->inputArea());
    }

    void restoreReturnFocus() {
        if (!dispatcher)
            return;
        const bool hadFocus = returnFocus.key || returnFocus.fallbackKey || returnFocus.index;
        dispatcher->setFocus(nullptr);
        dispatcher->restoreTabFocus(returnFocus);
        if (hadFocus && !dispatcher->focusedArea() && model.buffers.contains(model.activeBuffer))
            execute("buffer:" + model.activeBuffer);
    }

    void hideConfirmation() {
        if (confirmation.empty())
            return;
        stopOpening();
        confirmation.clear();
        confirmAction = {};
        confirmCurrent = {};
        confirmPanel->setVisible(false);
        if (!mode.empty() && panel) {
            panel->setVisible(true);
            if (dispatcher)
                dispatcher->setFocus(confirmReturnFocus);
        } else {
            owner.setVisible(false);
            owner.setHitTestVisible(false);
            owner.setExcludeSubtreeFromTabOrder(true);
            restoreReturnFocus();
        }
        confirmReturnFocus = nullptr;
    }

    static constexpr DataAction localData[] = {
        {"history", "Clear chat history…", "Clear local chat history?",
         "Delete saved messages and mentions from channels and direct chats, including closed "
         "conversations. Server logs, drafts and pending send recovery stay. Remote history is "
         "unchanged and may be fetched again manually or after reconnecting.",
         "Local chat history cleared. Server logs and drafts were kept."},
        {"logs", "Clear server logs…", "Clear local server logs?",
         "Delete saved server and soju account logs. Channel and direct chat history, drafts, "
         "and connections stay.",
         "Local server logs cleared. Chat history was kept."},
        {"drafts", "Clear drafts and send recovery…", "Clear drafts and send recovery?",
         "Delete saved and open drafts, pending or unconfirmed send recovery, and their "
         "unconfirmed local message copies. Confirmed chat messages stay. This cannot undo "
         "messages already sent.",
         "Drafts and send recovery cleared. Confirmed chat history was kept."},
        {"connections", "Remove saved connections…", "Remove all saved connections?",
         "Disconnect and remove every local network, soju account profile, and identity, "
         "including stored credentials. Chat history, server logs, drafts, and preferences "
         "stay. Remote accounts and networks, certificates, and keys are not deleted.",
         "Disconnected and removed all saved connections and identities."},
        {"preferences", "Reset preferences…", "Restore default preferences?",
         "Restore default appearance, audio, chat, upload settings, shortcuts, and workspace "
         "layout now. Retention limits, connections, history, drafts, and external theme files "
         "stay.",
         "Default preferences restored. Retention limits were kept."},
        {"cache", "Clear cache…", "Clear BlastIRC’s cache?",
         "Remove cached previews and other temporary assets owned by this BlastIRC session. "
         "Original files, remote uploads, and cache files from other sessions stay. "
         "BlastIRC may fetch assets again as needed.",
         "BlastIRC’s session cache cleared."},
        {"all", "Reset BlastIRC…", "Reset BlastIRC?",
         "Delete local chat history, server logs, drafts and send recovery, connections and "
         "stored credentials, preferences, learned transport policies (STS), and BlastIRC’s "
         "cache. Remote history, accounts, networks and uploads, and external theme, certificate, "
         "and key files stay. "
         "BlastIRC closes after a successful reset. The next launch starts fresh.",
         "BlastIRC reset. The next launch starts fresh."},
    };

    void dataStorage() {
        auto *desktop = section("data.desktop", "Desktop integration");
        toggle(*desktop, "Show system tray icon", model.settings.showTrayIcon,
               [this](bool value) { model.settings.showTrayIcon = value; });
        label(*desktop, "Closing the window keeps BlastIRC running only while a tray host or "
                        "the Blast Activity bar widget is available.");
        toggle(*desktop, "Preview channel messages in Blast Activity",
               model.settings.activityPreviews,
               [this](bool value) { model.settings.activityPreviews = value; });
        label(*desktop, "Share up to three unread channel messages with the Noctalia widget "
                        "while the session is unlocked. Direct messages show counts only.");
        auto *releases = section("data.releases", "Release checks");
        toggle(*releases, "Check GitHub for newer BlastIRC releases", model.settings.checkReleases,
               [this](bool value) { model.settings.checkReleases = value; });
        label(*releases, "Off by default. BlastIRC never installs updates; use your package "
                         "manager to update.");
        auto *data =
            section("data.local", "Local data",
                    "Choose what to remove from this device. Each action asks for confirmation.");
        for (const auto &action : localData) {
            if (action.token == "all")
                data = section("data.reset", "Reset BlastIRC",
                               "Remove all local data and start fresh on the next launch.");
            button(
                *data, action.button, [this, &action] { confirmData(action); },
                action.token == "all" ? ButtonVariant::Destructive : ButtonVariant::Default);
        }
    }

    void confirmData(const DataAction &action) {
        if (pendingSaveRequest)
            return;
        auto apply = [this, &action] {
            pendingData = &action;
            pendingSaveRequest = ++model.settingsSaveRequest;
            model.actions.push_back(
                {"clear-local-data", {}, std::string(action.token), {}, pendingSaveRequest});
            setFeedback("Applying local data changes…", false);
            if (saveButton)
                saveButton->setEnabled(false);
        };
        if (action.token == "all") {
            confirm("review-local-reset", action.title, action.message, "Review reset",
                    [this, apply = std::move(apply)] {
                        confirm("clear-local-all", "Permanently reset BlastIRC?",
                                "This cannot be undone. Delete all the local data just listed "
                                "and close BlastIRC?",
                                "Reset BlastIRC", apply);
                    });
        } else {
            confirm("clear-local-" + std::string(action.token), action.title, action.message,
                    action.button.substr(0, action.button.size() - std::string_view("…").size()),
                    std::move(apply));
        }
    }

    void clearHistory() { confirmData(localData[0]); }

    Input *profileField(Flex &parent, std::string_view caption, const std::string &key) {
        auto *field = text(parent, caption, "", {});
        field->setClearButtonEnabled(false);
        field->setEditValidator([](std::string_view, std::string_view, bool) { return false; });
        field->inputArea()->setTabFocusKey(key);
        if (caption == "Details" || caption == "Channels" || caption == "Error" ||
            caption == "Away" || caption == "Real name" || caption == "Server information") {
            field->setMultiline(true);
            metrics.back().kind = MetricKind::ProfileInput;
        }
        return field;
    }

    void profileValue(Input &field, const std::string &value) {
        const bool visible = !value.empty();
        auto *unit = field.parent();
        unit->setVisible(visible);
        unit->setParticipatesInLayout(visible);
        unit->setExcludeSubtreeFromTabOrder(!visible);
        if (!visible && dispatcher && dispatcher->focusedArea() == field.inputArea())
            dispatcher->setFocus(dispatcher->firstTabFocusUnder(panel));
        if (field.value() != value)
            field.setValue(value);
    }

    bool matchesProfileTarget(const WhoisProfile &profile, std::string_view nick) const {
        const auto network = model.networks.find(profile.server);
        const std::string_view mapping = network == model.networks.end()
                                             ? std::string_view{"rfc1459"}
                                             : std::string_view{network->second.caseMapping};
        return irc::casefold(nick, mapping) == irc::casefold(profile.target, mapping);
    }

    void updateProfile() {
        const auto &profile = model.whoisProfile;
        profileValue(*profileLoading, profile.loading ? "Requesting " + profile.target + "…" : "");
        profileValue(*profileError, profile.error);
        if (pendingPrivateNote && (!profile.privateNoteError.empty() ||
                                   profile.privateNote == *pendingPrivateNote)) {
            profileValue(*privateNoteStatus, profile.privateNoteError.empty()
                                                 ? "Saved on this device."
                                                 : profile.privateNoteError);
            pendingPrivateNote.reset();
        }
        const auto number = [](const std::string &text) -> std::optional<std::uint64_t> {
            std::uint64_t value = 0;
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
            if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
                return std::nullopt;
            return value;
        };
        static constexpr const char *captions[] = {
            "Nick",    "Username", "Host",   "Real name",          "Away",     "Idle",
            "Sign-on", "Account",  "Server", "Server information", "Channels", "Details",
            "Display name", "Color", "Time zone"};
        static constexpr const char *keys[] = {"nick",   "username",    "host",     "real-name",
                                               "away",   "idle",        "signon",   "account",
                                               "server", "server-info", "channels", "details",
                                               "display-name", "color", "timezone"};
        static constexpr std::size_t groups[] = {0, 0, 0, 0, 1, 1, 1, 2, 3, 3, 4, 1, 0, 0, 1};
        static constexpr const char *headings[] = {"Identity", "Status", "Account", "Server",
                                                   "Channels"};
        for (std::size_t index = 0; index < profile.records.size(); ++index) {
            const auto &record = profile.records[index];
            if (index == profileCards.size()) {
                ProfileCard card;
                auto body = column(12);
                card.body = body.get();
                page->addChild(std::move(body));
                auto *header = row(*card.body, false);
                auto avatar = std::make_unique<ProfileAvatar>();
                card.avatar = avatar.get();
                header->addChild(std::move(avatar));
                card.nick = label(*header, "", true);
                for (std::size_t group = 0; group < card.groups.size(); ++group) {
                    auto sectionBody = column(8, MetricKind::Section);
                    card.groups[group] = sectionBody.get();
                    label(*sectionBody, headings[group], true);
                    card.body->addChild(std::move(sectionBody));
                }
                for (std::size_t field = 0; field < card.fields.size(); ++field)
                    card.fields[field] =
                        profileField(*card.groups[groups[field]], captions[field],
                                     "blastirc.whois." + std::to_string(index) + "." + keys[field]);
                profileCards.push_back(card);
            }
            auto &card = profileCards[index];
            card.body->setVisible(true);
            card.body->setParticipatesInLayout(true);
            card.body->setExcludeSubtreeFromTabOrder(false);
            card.nick->setText(record.nick);
            card.nick->setColor(nickColor(model, record.nick, profile.server));
            std::string details;
            for (const auto &detail : record.details) {
                if (!details.empty())
                    details += '\n';
                details += detail;
            }
            std::string idle, signon;
            if (!record.idle.empty()) {
                if (const auto seconds = number(record.idle)) {
                    const auto part = [&](std::uint64_t count, const char *unit) {
                        if (count)
                            idle += std::to_string(count) + unit + " ";
                    };
                    part(*seconds / 86400, "d");
                    part(*seconds / 3600 % 24, "h");
                    part(*seconds / 60 % 60, "m");
                    idle += std::to_string(*seconds % 60) + " s";
                } else
                    idle = "Invalid duration";
            }
            if (!record.signon.empty()) {
                signon = "Invalid timestamp";
                if (const auto seconds = number(record.signon);
                    seconds && std::in_range<std::time_t>(*seconds)) {
                    const auto value = static_cast<std::time_t>(*seconds);
                    std::tm local{};
                    char text[128]{};
                    if (localtime_r(&value, &local) && local.tm_year >= -1899 &&
                        local.tm_year <= 8099 &&
                        std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S %Z", &local))
                        signon = text;
                }
            }
            const bool ownCard = matchesProfileTarget(profile, record.nick);
            const std::string empty;
            const auto metadata = [&](const char *key) -> const std::string * {
                if (ownCard)
                    if (const auto it = profile.metadata.find(key); it != profile.metadata.end())
                        return &it->second;
                return &empty;
            };
            const std::array<const std::string *, 15> values = {
                &record.nick, &record.username, &record.host, &record.realName, &record.away,
                &idle, &signon, &record.account, &record.server, &record.serverInfo,
                &record.channels, &details, metadata("display-name"), metadata("color"),
                metadata("timezone")};
            std::array<bool, 5> visible{};
            for (std::size_t field = 0; field < values.size(); ++field) {
                profileValue(*card.fields[field], *values[field]);
                visible[groups[field]] |= !values[field]->empty();
            }
            for (std::size_t group = 0; group < visible.size(); ++group) {
                card.groups[group]->setVisible(visible[group]);
                card.groups[group]->setParticipatesInLayout(visible[group]);
                card.groups[group]->setExcludeSubtreeFromTabOrder(!visible[group]);
            }
        }
        for (std::size_t index = profile.records.size(); index < profileCards.size(); ++index) {
            profileCards[index].body->setVisible(false);
            profileCards[index].body->setParticipatesInLayout(false);
            profileCards[index].body->setExcludeSubtreeFromTabOrder(true);
        }
        profileRevision = profile.revision;
    }

    void submitSidebarCategory() {
        const auto first = categoryName.find_first_not_of(" \t");
        if (first == std::string::npos || categoryName.size() > 200) {
            setFeedback("Use a nonempty category name up to 200 bytes.");
            return;
        }
        const auto name =
            categoryName.substr(first, categoryName.find_last_not_of(" \t") - first + 1);
        const auto folded = irc::casefold(name, "ascii");
        if (std::ranges::any_of(model.settings.sidebar.categories, [&](const auto &category) {
                return (!renamingCategory || category.id != categoryTarget) &&
                       irc::casefold(category.name, "ascii") == folded;
            })) {
            setFeedback("A sidebar category already has that name.");
            return;
        }
        model.actions.push_back({renamingCategory ? "sidebar-category-rename"
                                                  : "sidebar-category-create",
                                 categoryTarget, name, {}});
        dismiss();
    }

    void buildDcc() {
        label(*page, "Direct file transfers reveal your IP address to the peer. The first permitted "
                     "address to reach a listening socket can take the transfer. Secure DCC encrypts "
                     "the link but does not verify who the peer is.");
        label(*page, "For a passive offer the receiver listens. One side must be reachable; "
                     "a forwarded address listens on all interfaces. You can resume from a new "
                     "offer during this session. Resume does not verify the file contents.");
        text(*page, "Download folder (absolute path)", dccFolder,
             [this](const std::string &value) { dccFolder = value; });
        text(*page, "Listen address to advertise (blank uses IRC connection address)", dccAddress,
             [this](const std::string &value) { dccAddress = value; });
        text(*page, "Listen port (optional)", dccPort,
             [this](const std::string &value) { dccPort = value; });
        text(*page, "Peer IP for a listener (blank allows public peers only)", dccListenPeer,
             [this](const std::string &value) { dccListenPeer = value; });
        label(*page, "Enter the peer's exact IP address to allow a non-public peer to connect. "
                     "This limits who can connect but is not identity verification.");
        label(*page, "File offers and transfers", true);
        dccEmpty = label(*page, "No direct file transfers.");
        auto list = column(10);
        dccList = list.get();
        page->addChild(std::move(list));
        label(*page, "Send a file · " + std::string(serverDisplayName(model, dccServer)), true);
        text(*page, "Recipient nickname", dccPeer,
             [this](const std::string &value) { dccPeer = value; });
        toggle(*page, "Secure DCC (TLS, peer identity not verified)", dccSecure,
               [this](bool value) { dccSecure = value; });
        toggle(*page, "Passive send (ask the recipient to listen)", dccPassive,
               [this](bool value) {
                   dccPassive = value;
                   dccSend->setText(dccPassive ? "Send passive offer" : "Offer to first unauthenticated peer");
               });
        dccPicked = label(*page, "No file selected.");
        auto *controls = row(*page, false);
        dccChoose = button(*controls, "Choose file…", [this] {
            const auto network = model.networks.find(dccServer);
            if (network == model.networks.end() || network->second.state != "Ready")
                return;
            model.dcc.status.clear();
            dccFile = {};
            dccGeneration = network->second.transportGeneration;
            dccPicking = dccPicker.open("Choose a local file for Direct IRC transfer");
            if (!dccPicking)
                model.dcc.status = "The file chooser could not start.";
        });
        dccSend = button(*controls, dccPassive ? "Send passive offer" : "Offer to first unauthenticated peer", [this] {
            if (dccFile.path.empty()) return;
            Action action{"dcc-send", dccServer, dccFile.path, {}};
            action.attributes = {{"name", dccFile.name}, {"peer", dccPeer}, {"address", dccAddress},
                                 {"port", dccPort}, {"generation", std::to_string(dccGeneration)},
                                 {"listen-peer", dccListenPeer}};
            if (dccSecure) action.attributes["secure"] = "";
            if (dccPassive) action.attributes["passive"] = "";
            else action.attributes["first-peer"] = "";
            action.dccFile = dccFile.identity;
            model.actions.push_back(std::move(action));
        }, ButtonVariant::Primary);
        updateDcc();
    }

    void updateDcc() {
        if (dccPicking) {
            if (auto pick = dccPicker.poll()) {
                dccPicking = false;
                if (pick->status == platform::FilePickerStatus::Picked)
                    dccFile = std::move(pick->file);
                else if (pick->status == platform::FilePickerStatus::Error)
                    model.dcc.status = std::move(pick->error);
            }
        }
        const auto network = model.networks.find(dccServer);
        const bool ready = network != model.networks.end() && network->second.state == "Ready" &&
                           !usesNetworkProxy(model, dccServer);
        const bool current = ready && network->second.transportGeneration == dccGeneration;
        dccChoose->setEnabled(ready && !dccPicking && !dccPicker.busy());
        dccSend->setEnabled(current && !dccPeer.empty() && !dccFile.path.empty());
        dccPicked->setText(dccPicking ? "Waiting for the local file chooser…" :
                           dccFile.path.empty() ? "No file selected." :
                           !current ? "IRC connection changed; choose the file again." :
                           dccFile.name + " · " + std::to_string(dccFile.size) + " bytes");
        setFeedback(model.dcc.status);
        const auto &transfers = model.dcc.transfers;
        dccEmpty->setVisible(transfers.empty());
        dccEmpty->setParticipatesInLayout(transfers.empty());
        std::erase_if(dccCards, [&](auto &entry) {
            if (transfers.contains(entry.first)) return false;
            detach(entry.second.body, *dccList);
            return true;
        });
        for (const auto &[id, view] : transfers) {
            auto [entry, added] = dccCards.try_emplace(id);
            auto &card = entry->second;
            if (added) {
                auto body = column(6);
                card.body = body.get();
                card.heading = label(*body, "", true);
                card.status = label(*body, "");
                auto *controls = row(*body, false);
                constexpr std::array captions = {"Accept file", "Resume partial", "Decline", "Cancel",
                                                "Retry", "Remove", "Approve this endpoint"};
                constexpr std::array actions = {"dcc-accept", "dcc-resume", "dcc-cancel", "dcc-cancel",
                                               "dcc-retry", "dcc-remove", "dcc-approve-endpoint"};
                for (std::size_t i = 0; i < actions.size(); ++i) {
                    card.actions[i] = button(*controls, captions[i], [this, id, type = actions[i]] {
                        const auto &shown = dccCards.at(id);
                        Action action{type, {}, dccFolder, {}, id};
                        action.attributes = {{"address", dccAddress}, {"port", dccPort},
                                             {"offer", std::to_string(shown.revision)},
                                             {"listen-peer", dccListenPeer}};
                        const std::string_view command = type;
                        if (shown.firstPeer && (command == "dcc-accept" || command == "dcc-resume" ||
                                               command == "dcc-retry"))
                            action.attributes["first-peer"] = "";
                        if (command == "dcc-approve-endpoint" ||
                            (shown.nonPublic && (command == "dcc-accept" || command == "dcc-resume"))) {
                            action.attributes["peer-address"] = shown.address;
                            action.attributes["peer-port"] = std::to_string(shown.port);
                        }
                        model.actions.push_back(std::move(action));
                    });
                    card.actions[i]->inputArea()->setTabFocusKey("blastirc.dcc." + std::to_string(id)
                                                               + "." + std::to_string(i));
                }
                dccList->addChild(std::move(body));
            }
            if (!added && card.state == view.state && card.revision == view.offerRevision &&
                card.bytes == view.bytes && card.detail == view.detail && card.tls == view.tls &&
                card.address == view.address && card.port == view.port)
                continue;
            card.state = view.state;
            card.revision = view.offerRevision;
            card.bytes = view.bytes;
            card.detail = view.detail;
            card.tls = view.tls;
            card.address = view.address;
            card.port = view.port;
            card.firstPeer = view.listener;
            card.nonPublic = !view.listener && !view.address.empty() && !dcc::publicAddress(view.address);
            card.heading->setText(view.name + (view.outgoing ? " → " : " ← ") + view.peer +
                                  " · " + std::string(serverDisplayName(model, view.server)));
            auto detail = std::string(view.secure ? "Secure DCC (TLS, unauthenticated)" : "Plain DCC") +
                          " · " + std::to_string(view.bytes) + " / " + std::to_string(view.size) + " bytes";
            if (!view.tls.empty()) detail += " · " + view.tls;
            if (!view.address.empty()) {
                detail += view.listener ? "\nAdvertised endpoint: " : "\nPeer endpoint: ";
                detail += view.address.find(':') == std::string::npos ? view.address : '[' + view.address + ']';
                detail += ':' + std::to_string(view.port);
            } else if (view.state == DccState::Offered && view.listener) {
                detail += "\nPassive offer: accepting opens a direct listener.";
            }
            if (!view.detail.empty()) detail += '\n' + view.detail;
            card.status->setText(detail);
            card.actions[0]->setText(view.listener ? "Accept first unauthenticated peer" :
                                     card.nonPublic ? "Accept non-public endpoint" : "Accept file");
            card.actions[1]->setText(view.listener ? "Resume with first unauthenticated peer" :
                                     card.nonPublic ? "Resume from non-public endpoint" : "Resume partial");
            card.actions[4]->setText(view.outgoing && view.listener ?
                                     "Retry with first unauthenticated peer" : "Retry");
            card.actions[5]->setText(view.state == DccState::Complete ? "Clear entry" :
                                     view.bytes && !view.outgoing ? "Discard partial" : "Remove entry");
            const bool offered = view.state == DccState::Offered;
            const bool failed = view.state == DccState::Failed || view.state == DccState::Canceled;
            const bool awaitingEndpoint = view.state == DccState::AwaitingEndpoint;
            const std::array shown = {offered, offered && view.resumable, offered,
                                      view.state == DccState::Waiting || view.state == DccState::Running || awaitingEndpoint,
                                      failed, failed || view.state == DccState::Complete, awaitingEndpoint};
            for (std::size_t i = 0; i < shown.size(); ++i) {
                card.actions[i]->setVisible(shown[i]);
                card.actions[i]->setParticipatesInLayout(shown[i]);
                card.actions[i]->setExcludeSubtreeFromTabOrder(!shown[i]);
            }
        }
    }

    void showChatSummaryTopic(std::string_view conversation,
                              std::function<void(std::string)> submit) {
        if (pendingData || (setupOpen() && pendingSaveRequest))
            return;
        beginPanel("chat-summary-topic", "Summarize a topic", false);
        rebuildPage(false);
        label(*page, conversation, true);
        chatSummaryTopicField = text(*page, "Topic to focus on", "", {});
        chatSummaryTopicField->setPlaceholder("e.g. installation problems");
        chatSummaryTopicField->inputArea()->setTabFocusKey("blastirc.chat-summary.topic");
        chatSummaryTopicField->setOnSubmit([this](const std::string &) { submitChatSummaryTopic(); });
        label(*page, "Uses the same recent messages as a regular summary.");
        chatSummaryTopicSubmit = std::move(submit);
        focusFirst();
    }

    void submitChatSummaryTopic() {
        const auto &value = chatSummaryTopicField->value();
        constexpr std::string_view whitespace = " \t\r\n";
        const auto first = value.find_first_not_of(whitespace);
        if (first == std::string::npos) {
            setFeedback("Enter a topic to summarize.");
            return;
        }
        auto topic = value.substr(first, value.find_last_not_of(whitespace) - first + 1);
        auto submit = std::move(chatSummaryTopicSubmit);
        dismiss();
        submit(std::move(topic));
    }

    static void setSummaryVisible(Node &node, bool show) {
        node.setVisible(show);
        node.setParticipatesInLayout(show);
        node.setExcludeSubtreeFromTabOrder(!show);
    }

    void stopChatSummaryProgress() {
        if (chatSummarySpinner) {
            chatSummarySpinner->stop();
            chatSummarySpinner = nullptr;
        }
    }

    void showChatSummary(std::string_view conversation, std::string_view topic) {
        if (pendingData || (setupOpen() && pendingSaveRequest))
            return;
        beginPanel("chat-summary", "Chat summary", false);
        rebuildPage(false);
        chatSummaryStage = ChatSummaryStage::Loading;
        chatSummaryFocused = !topic.empty();
        chatSummaryResult = nullptr;
        auto *metadata = row(*page, false);
        auto *source = label(*metadata, conversation);
        source->setFlexGrow(1.f);
        source->setMaxLines(1);
        source->setEllipsize(TextEllipsize::End);
        source->setColor(colorSpecFromRole(ColorRole::OnSurfaceVariant));
        chatSummaryCount = label(*metadata, "");
        chatSummaryCount->setColor(colorSpecFromRole(ColorRole::OnSurfaceVariant));
        setSummaryVisible(*chatSummaryCount, false);
        if (chatSummaryFocused) {
            auto focusText = "Focus: " + std::string(topic);
            auto *focus = label(*page, focusText);
            focus->setTooltip(focusText);
            focus->setMaxLines(2);
            focus->setEllipsize(TextEllipsize::End);
        }
        chatSummaryProgress = row(*page, false);
        padding(*chatSummaryProgress, 10);
        track(chatSummaryProgress, MetricKind::Section);
        auto spinner = std::make_unique<Spinner>();
        spinner->setHitTestVisible(false);
        chatSummarySpinner = spinner.get();
        chatSummaryProgress->addChild(std::move(spinner));
        chatSummaryStatus = label(*chatSummaryProgress, "Loading saved messages…");
        focusFirst();
    }

    void setChatSummaryMessageCount(std::size_t count) {
        if (mode != "chat-summary")
            return;
        chatSummaryCount->setText(std::to_string(count) + (count == 1 ? " message" : " messages"));
        setSummaryVisible(*chatSummaryCount, true);
        chatSummaryStatus->setText("Summarizing conversation…");
    }

    void finishChatSummary(const std::string &text, bool error) {
        if (mode != "chat-summary")
            return;
        chatSummaryStage = error ? ChatSummaryStage::Failed : ChatSummaryStage::Ready;
        stopChatSummaryProgress();
        setSummaryVisible(*chatSummaryProgress, false);
        chatSummaryClose->setText("Close");
        if (error)
            label(*page, "Could not summarize", true)->setColor(colorSpecFromRole(ColorRole::Error));
        chatSummaryResult = profileField(*page, "", "blastirc.chat-summary.result");
        chatSummaryResult->setMultiline(true);
        if (error) {
            profileValue(*chatSummaryResult, text);
        } else {
            chatSummaryMarkdown = text;
            auto rendered = renderSummaryMarkdown(text);
            profileValue(*chatSummaryResult, rendered.text);
            chatSummaryResult->setDisplayProjector(
                [markup = std::move(rendered.markup)](std::string_view plain) {
                    std::vector<std::size_t> offsets(plain.size() + 1);
                    std::iota(offsets.begin(), offsets.end(), std::size_t{0});
                    return Input::DisplayProjection{std::string(plain), markup, markup,
                                                    std::move(offsets)};
                });
        }
        chatSummaryResult->selectAll();
        chatSummaryResult->moveCaretLeft();
        chatSummaryCopy->setText(error ? "Copy details" : "Copy Markdown");
        chatSummaryCopy->setEnabled(Input::textClipboard() != nullptr);
        setSummaryVisible(*chatSummarySelect, !error);
        setSummaryVisible(*chatSummaryFooter, true);
        focusFirst();
    }

    void open(std::string_view name) {
        if (pendingData || (setupOpen() && pendingSaveRequest))
            return;
        if (name.starts_with("sidebar-category-create:") ||
            name.starts_with("sidebar-category-rename:")) {
            renamingCategory = name.starts_with("sidebar-category-rename:");
            categoryTarget = name.substr(name.find(':') + 1);
            categoryName.clear();
            if (renamingCategory) {
                const auto &sidebar = model.settings.sidebar;
                const auto category = sidebar.category(categoryTarget);
                if (category == sidebar.categories.end())
                    return;
                categoryName = category->name;
            }
            beginPanel("sidebar-category", renamingCategory ? "Rename category" : "New category",
                       false);
            rebuildPage();
            return;
        }
        if (name == "dcc" || name == "dcc-request") {
            dccPicker.cancel();
            dccPicking = false;
            dccFile = {};
            dccListenPeer.clear();
            if (name == "dcc") {
                const auto active = model.buffers.find(model.activeBuffer);
                dccServer = active == model.buffers.end() ? std::string{} : active->second.server;
                dccPeer = active != model.buffers.end() && active->second.kind == "query"
                              ? active->second.target : std::string{};
                dccSecure = dccPassive = false;
            } else {
                dccServer = model.dcc.server;
                dccPeer = model.dcc.peer;
                dccSecure = model.dcc.secure;
                dccPassive = model.dcc.passive;
            }
            if (dccFolder.empty())
                if (const char *downloads = g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD))
                    dccFolder = downloads;
            model.dcc.status.clear();
            beginPanel("dcc", "Direct file transfers", false);
            rebuildPage();
            return;
        }
        if (name.starts_with("review-certificate:")) {
            reviewCertificate(name.substr(std::string_view("review-certificate:").size()));
            return;
        }
        if (name == "first-run" || name == "add-server" || name == "add-soju-account") {
            openSetup(name);
            return;
        }
        if (name.starts_with("status-details:")) {
            statusSnapshot = name.substr(15);
            beginPanel("status-details", "Status details", false);
            rebuildPage();
            return;
        }
        if (name == "settings-uploads" || name == "settings-data") {
            tab = name == "settings-data" ? Tab::Data : Tab::Chat;
            beginPanel("settings", "Settings", true);
            rebuildPage();
            return;
        }
        const auto separator = name.find(':');
        if (separator != std::string_view::npos &&
            (name.starts_with("manage-soju:") || name.starts_with("add-soju-network:") ||
             name.starts_with("edit-soju-network:") || name.starts_with("delete-soju-network:"))) {
            const std::string target(name.substr(separator + 1));
            auto selected = std::find_if(model.servers.begin(), model.servers.end(),
                                         [&](const auto &entry) { return entry.name == target; });
            if (selected == model.servers.end())
                return;
            const auto id = selected->sojuNetworkId;
            const std::string parent =
                selected->sojuParent.empty() ? selected->name : selected->sojuParent;
            selected =
                std::find_if(model.servers.begin(), model.servers.end(), [&](const auto &entry) {
                    return entry.name == parent && entry.sojuAccount;
                });
            if (selected == model.servers.end())
                return;
            serverIndex = std::size_t(selected - model.servers.begin());
            sojuEditParent = parent;
            sojuEditId.clear();
            sojuEditMode = name.starts_with("edit-soju-network:");
            sojuEditAttributes.clear();
            sojuEditChanges.clear();
            if (name.starts_with("edit-soju-network:")) {
                sojuEditId = id;
                const auto runtime = model.networks.find(parent);
                if (runtime != model.networks.end()) {
                    const auto remote = runtime->second.sojuNetworks.find(id);
                    if (remote != runtime->second.sojuNetworks.end()) {
                        sojuEditId = id;
                        sojuEditAttributes = remote->second.attributes;
                        sojuEditAttributes.erase("pass");
                        sojuEditAttributes.erase("sasl-password");
                    }
                }
            }
            tab = Tab::Servers;
            beginPanel("settings", "Settings", true);
            rebuildPage();
            if (name.starts_with("delete-soju-network:") && !id.empty())
                deleteSojuNetwork(parent, id);
            return;
        }
        if (name == "clear-history") {
            if (mode != "settings")
                open("settings-data");
            clearHistory();
            return;
        }
        if (name.starts_with("server:")) {
            const auto target = name.substr(7);
            const auto found =
                std::find_if(model.servers.begin(), model.servers.end(),
                             [&](const auto &server) { return server.name == target; });
            if (found != model.servers.end())
                serverIndex = std::size_t(found - model.servers.begin());
            tab = Tab::Servers;
            beginPanel("settings", "Settings", true);
            rebuildPage();
            if (found == model.servers.end())
                setFeedback("No saved network named '" + std::string(target) + "'.");
            return;
        }
        if (name == "networks") {
            tab = Tab::Servers;
            beginPanel("settings", "Settings", true);
        } else if (name == "settings") {
            beginPanel("settings", "Settings", true);
        } else if (name == "search") {
            if (model.activeBuffer == GlobalSearchBufferId || model.activeBuffer == BookmarksBufferId)
                return open("global-search");
            if (model.activeBuffer == GlobalMentionsBufferId)
                return open("activity-filter");
            searchQuery.clear();
            searchBuffer = model.activeBuffer;
            beginPanel("search", "Search conversation", false);
        } else if (name == "global-search" || name == "activity-filter") {
            beginPanel(std::string(name),
                       name == "global-search" ? "Global history search" : "Filter activity", false);
        } else if (name == "topic") {
            topicBuffer = model.activeBuffer;
            const auto found = model.buffers.find(topicBuffer);
            editedTopic = found == model.buffers.end() ? "" : found->second.topic;
            beginPanel("topic", "Channel topic", false);
        } else if (name.starts_with("nick-color:")) {
            nick = name.substr(11);
            beginPanel("nick-color", "Nick color: " + nick, false);
        } else if (name == "config-error") {
            if (model.status.starts_with("Configuration was not loaded;") ||
                model.status.starts_with("Configuration errors must be fixed before saving;"))
                configMessage = model.status;
            beginPanel("config-error", "Configuration not loaded", false);
        } else if (name == "recovery") {
            beginPanel("recovery", "Interrupted send recovery", false);
        } else {
            return;
        }
        rebuildPage(name != "settings");
        if (name == "settings" && dispatcher)
            dispatcher->setFocus(settingsSearch->inputArea());
    }

    void dismiss() {
        if (!confirmation.empty()) {
            hideConfirmation();
            return;
        }
        if (mode.empty())
            return;
        if (pendingData || (setupOpen() && pendingSaveRequest))
            return;
        if (setupOpen()) {
            setup = {};
            if (std::exchange(setupFromSettings, false)) {
                open("networks");
                return;
            }
            stopOpening();
            detach(panel, owner);
            panel = nullptr;
            feedback = nullptr;
            setupConnect = saveButton = nullptr;
            page = nullptr;
            scroll = nullptr;
        }
        stopOpening();
        stopRecording(false);
        if (mode == "whois") {
            model.whoisProfile.open = false;
            model.whoisProfile.loading = false;
            ++model.whoisProfile.revision;
        }
        if (mode == "channel-tools") {
            model.channelTools.open = false;
        }
        if (mode == "channel-directory" && model.channelDirectory.request == directoryRendered.request)
            model.channelDirectory.open = false;
        if (mode == "dcc") {
            dccPicker.cancel();
            dccPicking = false;
            dccFile = {};
            dccCards.clear();
        }
        if (dispatcher)
            dispatcher->setFocus(nullptr);
        if (mode == "chat-summary") {
            stopChatSummaryProgress();
            if (chatSummaryResult) {
                chatSummaryResult->setDisplayProjector({});
                chatSummaryResult->setValue("");
            }
            chatSummaryMarkdown.clear();
            chatSummaryResult = nullptr;
            chatSummaryStatus = chatSummaryCount = nullptr;
        } else if (mode == "chat-summary-topic") {
            chatSummaryTopicField->setValue("");
            chatSummaryTopicField = nullptr;
            chatSummaryTopicSubmit = {};
        } else if (mode == "settings") {
            chatAgentTest.reset();
        }
        mode.clear();
        pendingAddresses.clear();
        saveFeedbackActive = false;
        owner.setVisible(false);
        owner.setHitTestVisible(false);
        owner.setExcludeSubtreeFromTabOrder(true);
        restoreReturnFocus();
    }

    void desktopNotices(bool composing) {
        if (composing || !confirmation.empty() || pendingSaveRequest || pendingData)
            return;
        if (!model.incomingIrcLinks.empty() && (mode.empty() || mode == "first-run")) {
            auto url = std::move(model.incomingIrcLinks.front());
            model.incomingIrcLinks.pop_front();
            auto destination = irc::parseLink(url);
            if (!destination)
                return;
            const auto *saved = ircLinkProfile(model, *destination);
            const bool tls = saved ? saved->tls : destination->tls;
            if (saved && destination->tls) {
                model.actions.push_back({"open-irc-link", saved->name, std::move(url), {}});
                return;
            }
            const auto &host = destination->host;
            auto message = (host.find(':') == host.npos ? host : "[" + host + "]") + ":" +
                           std::to_string(destination->port);
            if (saved)
                message += "\nSaved network: " + std::string(serverDisplayName(model, saved->name));
            for (const auto &target : destination->channels)
                message += "\n" + target;
            message += tls ? "\nUses TLS." : "\nPlaintext may expose messages and credentials.";
            confirm("open-irc-link", saved ? "Open IRC link?" : "Review a new IRC connection?",
                    message, saved ? "Open" : "Review connection",
                    [this, url = std::move(url), link = std::move(*destination),
                     server = saved ? saved->name : std::string{}] {
                        if (!server.empty())
                            model.actions.push_back({"open-irc-link", server, url, {}});
                        else
                            openSetup(model.firstRun ? "first-run" : "add-server", false, &link);
                    });
        } else if (mode.empty() && model.settings.checkReleases && !model.newerRelease.empty()) {
            const auto release = std::exchange(model.newerRelease, {});
            confirm("new-release", "A newer BlastIRC release is available",
                    "Release " + release + " is available. If BlastIRC was installed by a package "
                    "manager, update it there.",
                    "Open release page",
                    [] {
                        g_app_info_launch_default_for_uri_async(
                            releasePage, nullptr, nullptr,
                            [](GObject *, GAsyncResult *result, gpointer) {
                                GError *error = nullptr;
                                g_app_info_launch_default_for_uri_finish(result, &error);
                                if (error) {
                                    g_warning("Could not open the BlastIRC release page: %s",
                                              error->message);
                                    g_error_free(error);
                                }
                            },
                            nullptr);
                    },
                    [this] { return model.settings.checkReleases; });
        }
    }

    void sync(float width, float height, float scale) {
        if (mode == "dcc")
            updateDcc();
        if (model.settings.reducedMotion || model.settings.fx == FxLevel::Off)
            stopOpening();
        if (confirmCurrent && !confirmCurrent())
            hideConfirmation();
        const auto &profile = model.whoisProfile;
        if (mode == "whois" && !profile.open)
            dismiss();
        // Native focus loss cancels preedit; wait rather than discard an in-flight composition.
        const auto *focused = dispatcher ? dispatcher->focusedArea() : nullptr;
        const auto *native =
            focused ? dynamic_cast<const Input *>(focused->textInputClient()) : nullptr;
        const bool composing = native && native->composing();
        desktopNotices(composing);
        const auto &tools = model.channelTools;
        if (mode == "moderation" && moderationReview)
            moderationReview->setEnabled(
                moderationTargetCurrent() &&
                Dialogs::moderationAllowed(model, moderationBuffer, moderationNick) &&
                model.buffers.at(moderationBuffer).server == moderationServer &&
                model.networks.at(moderationServer).sessionGeneration == moderationGeneration);
        if (mode == "channel-tools" && !tools.open)
            dismiss();
        if (tools.open && (mode.empty() || mode == "channel-tools") && confirmation.empty() &&
            !composing) {
            if (mode != "channel-tools" || toolsBuffer != tools.buffer ||
                toolsGeneration != tools.sessionGeneration) {
                toolsBuffer = tools.buffer;
                toolsServer = tools.server;
                const auto source = model.buffers.find(toolsBuffer);
                toolsTarget = source == model.buffers.end() ? "Channel source unavailable"
                                                            : source->second.target;
                toolsGeneration = tools.sessionGeneration;
                serviceNick = "ChanServ";
                beginPanel("channel-tools", "Channel tools", false);
                rebuildPage();
            }
            updateChannelTools();
        }
        const auto &directory = model.channelDirectory;
        if (mode == "channel-directory" && !directory.open)
            dismiss();
        if (directory.open && (mode.empty() || mode == "channel-directory") &&
            confirmation.empty() && !composing) {
            if (mode != "channel-directory" || directoryRendered.server != directory.server) {
                directoryNameFilter.clear();
                directoryTopicFilter.clear();
                directoryUsersFilter.clear();
                beginPanel("channel-directory", "Channel directory", false);
                rebuildPage();
            }
            updateChannelDirectory();
        }
        if (profile.open && !profile.requestId.empty() && (mode.empty() || mode == "whois") &&
            confirmation.empty() && !composing) {
            if (mode != "whois" || profileRequest != profile.requestId) {
                profileRequest = profile.requestId;
                beginPanel("whois", "WHOIS profile", false);
                rebuildPage();
            } else if (profileRevision != profile.revision) {
                updateProfile();
            }
        }
        if (mode == "whois")
            for (std::size_t index = 0;
                 index < std::min(profileCards.size(), profile.records.size()); ++index) {
                const auto &nick = profile.records[index].nick;
                profileCards[index].avatar->sync(
                    model, nick, profile.server,
                    matchesProfileTarget(profile, nick) ? std::string_view(profile.avatarPath) : "",
                    scale);
            }
        if (recordingButton && dispatcher &&
            dispatcher->focusedArea() != recordingButton->inputArea())
            stopRecording(false);
        if (bindingConflicts && lastConflictBindings != model.settings.bindings) {
            lastConflictBindings = model.settings.bindings;
            std::string warning;
            for (auto first = model.settings.bindings.begin();
                 first != model.settings.bindings.end(); ++first) {
                if (first->second.empty())
                    continue;
                for (auto second = std::next(first); second != model.settings.bindings.end();
                     ++second) {
                    if (second->second.empty() ||
                        !ui_logic::bindingConflicts(first->second, second->second))
                        continue;
                    if (!warning.empty())
                        warning += '\n';
                    warning += std::string(commandDisplayName(first->first)) + " / " +
                               std::string(commandDisplayName(second->first)) +
                               ": overlapping shortcuts";
                }
            }
            showBindingWarning(*bindingConflicts, warning);
        }
        if (topicTitle) {
            const auto found = model.buffers.find(topicBuffer);
            if (found != model.buffers.end())
                topicTitle->setText((found->second.kind == "server" ? std::string("Server log")
                                                                    : found->second.target) +
                                    " · " +
                                    std::string(serverDisplayName(model, found->second.server)));
        }
        retired.clear();
        zoom = std::max(.1f, scale);
        applyMetrics();
        const auto fill = themeForegroundColor("surface");
        if (panel)
            panel->setFill(fill);
        confirmPanel->setFill(fill);
        owner.setSize(width, height);
        dim->setSize(width, height);
        blocker->setSize(width, height);
        if (themeStatus && lastThemeSource != themeSource()) {
            lastThemeSource = themeSource();
            themeStatus->setText("Active palette: " + lastThemeSource +
                                 " · Reduced motion / Effects Off disables transitions");
        }
        if (backgroundBlurStatus)
            backgroundBlurStatus->setText(backgroundBlurHelp());
        if (applicationStatus && lastApplicationStatus != model.status) {
            lastApplicationStatus = model.status;
            applicationStatus->setText(
                model.status.empty() ? "" : "Application feedback: " + model.status);
            applicationStatus->setVisible(!model.status.empty());
            applicationStatus->setParticipatesInLayout(!model.status.empty());
        }
        if (pendingSaveRequest && model.settingsSaveResult.requestId == pendingSaveRequest) {
            const auto &result = model.settingsSaveResult;
            pendingSaveRequest = 0;
            const bool close = std::exchange(closeAfterSave, false);
            if (setupOpen()) {
                model.connectionSetup.reset();
                if (result.success) {
                    setupFromSettings = false;
                    dismiss();
                } else {
                    setFeedback(result.error);
                    setupConnect->setEnabled(true);
                }
            } else if (const auto *data = std::exchange(pendingData, nullptr)) {
                const bool removedConnections =
                    (data->token == "connections" || data->token == "all") &&
                    model.servers.empty() && model.identities.empty();
                if (removedConnections) {
                    networkOptions.clear();
                    pendingAddresses.clear();
                    sojuEditParent.clear();
                    sojuEditId.clear();
                    sojuEditAttributes.clear();
                    sojuEditChanges.clear();
                    sojuEditMode = false;
                }
                if (mode == "settings" &&
                    ((result.success && data->token == "preferences") || removedConnections)) {
                    categoryPages.fill(nullptr);
                    rebuildPage(false);
                    if (dispatcher && !dispatcher->focusedArea())
                        dispatcher->setFocus(settingsSearch->inputArea());
                    applyMetrics();
                }
                setFeedback(result.success ? data->result : result.error, !result.success);
            } else if (saveFeedbackActive) {
                saveFeedbackActive = false;
                logInfo("Settings save {} {}", result.requestId,
                        result.success ? "completed" : "failed");
                if (result.success && close)
                    dismiss();
                else
                    setFeedback(result.success ? "Save completed." : result.error, !result.success);
            }
        }
        if (saveButton)
            saveButton->setEnabled(!pendingSaveRequest);
        if (motionStatus)
            motionStatus->setText(
                model.settings.fx == FxLevel::Off
                    ? "Effective: event motion and event sounds are off. Physics values are kept."
                : model.settings.reducedMotion
                    ? "Effective: motion is disabled by Reduced motion. Enabled sound remains; "
                      "physics values are kept."
                    : "Effective: event motion is enabled; physics values below apply to events.");
        if (soundStatus)
            soundStatus->setText(
                model.settings.fx == FxLevel::Off ? "Effective: event sounds are muted by Effects "
                                                    "Off; your sound settings remain."
                : !model.settings.sound
                    ? "Effective: Sound enabled is off; volumes and cue preferences remain."
                : model.settings.masterVolume <= 0
                    ? "Effective: master volume is zero; enabled cues are silent."
                    : "Effective: enabled cues can play at the saved volumes. Reduced motion "
                      "does not mute sound.");
        if (cursorStatus) {
            const auto &settings = model.settings;
            const std::string_view status =
                settings.cursorBlink == "off" && !settings.cursorTrail
                    ? "Effective: cursor blink and trail are off."
                : settings.fx == FxLevel::Off
                    ? "Effective: cursor blink and trail suppressed by Effects Off."
                : settings.reducedMotion
                    ? "Effective: cursor blink and trail suppressed by Reduced motion."
                    : "Effective: selected blink and trail settings apply in the focused composer.";
            if (cursorStatus->text() != status)
                cursorStatus->setText(std::string(status));
        }
        bool serverSourcePresent = true;
        if (displayedServer) {
            const auto index = resolveServer(displayedServer);
            serverSourcePresent = index < model.servers.size();
            if (serverSourcePresent) {
                serverIndex = index;
                updateConnectionStatus(model.servers[index]);
                updateCertificateControls(&model.servers[index]);
            } else {
                updateCertificateControls(nullptr);
                if (connectButton)
                    connectButton->setEnabled(false);
                for (auto *control : sojuMutationButtons)
                    control->setEnabled(false);
            }
        }
        if (networkPicker &&
            !std::equal(networkOptions.begin(), networkOptions.end(), model.servers.begin(),
                        model.servers.end(), [this](const auto &option, const auto &profile) {
                            return option.key == profile.name &&
                                   option.caption == networkCaption(profile) &&
                                   option.parentCaption == networkParentCaption(profile);
                        })) {
            networkPicker->setOptions(networkLabels());
            if (serverSourcePresent && displayedServer)
                networkPicker->setSelectedIndexSilently(serverIndex);
            else
                networkPicker->clearSelection();
        }
        updateIdentityScope();
        if (serverSourcePresent && connectButton && serverIndex < model.servers.size()) {
            const bool reconnect = networkIsLive(model.servers[serverIndex]);
            connectButton->setText(reconnect ? "Save and reconnect" : "Save and connect");
            connectButton->setEnabled(!pendingSaveRequest);
        }
        if (serverSourcePresent && sojuStatus && serverIndex < model.servers.size()) {
            const auto runtime = model.networks.find(model.servers[serverIndex].name);
            const bool capable = runtime != model.networks.end() &&
                                 runtime->second.state == "Ready" &&
                                 runtime->second.caps.contains("soju.im/bouncer-networks");
            const bool pending =
                runtime != model.networks.end() && runtime->second.sojuMutationPending;
            if (runtime == model.networks.end())
                sojuStatus->setText("Connect this account to discover and manage remote networks.");
            else if (!runtime->second.sojuMutationError.empty())
                sojuStatus->setText("Request failed: " + runtime->second.sojuMutationError);
            else if (pending)
                sojuStatus->setText("Remote request pending acknowledgement.");
            else if (runtime->second.sojuMutationSucceeded)
                sojuStatus->setText(
                    "Remote request acknowledged by soju. Refresh displayed catalog.");
            else if (!capable)
                sojuStatus->setText(
                    "Remote management unavailable: " +
                    (runtime->second.retrying ? "Retrying" : runtime->second.state) +
                    ". The server must support soju.im/bouncer-networks.");
            else
                sojuStatus->setText(
                    runtime->second.sojuDiscoveryComplete
                        ? "Remote catalog received. Refresh displayed catalog after changes."
                        : "Waiting for the remote catalog.");
            for (auto *control : sojuMutationButtons)
                control->setEnabled(capable && !pending);
            const bool targetAvailable =
                !sojuEditMode || (runtime != model.networks.end() &&
                                  runtime->second.sojuNetworks.contains(sojuEditId));
            if (!targetAvailable) {
                if (sojuSubmit)
                    sojuSubmit->setEnabled(false);
                sojuStatus->setText(
                    "The selected remote network is unavailable. Editing is disabled; "
                    "no create request will be substituted.");
            }
        }
        if (fontFamily != themeUiFont().family || fontFeatures != themeUiFont().features ||
            fontWeight != themeUiFont().weight) {
            fontFamily = themeUiFont().family;
            fontFeatures = themeUiFont().features;
            fontWeight = themeUiFont().weight;
            refreshFonts(owner);
            for (const auto &metric : metrics)
                if (metric.explicitBold) {
                    auto *caption = metric.kind == MetricKind::Button
                                        ? static_cast<Button *>(metric.node)->label()
                                        : static_cast<Label *>(metric.node);
                    caption->setFontWeight(FontWeight::Bold);
                }
        }
        if (chatAgentTest) {
            if (auto result = chatAgentTest->takeResult()) {
                chatAgentTest.reset();
                chatAgentModels = std::move(result->models);
                updateChatAgentModels();
                if (!result->error.empty()) {
                    showChatAgentTestStatus(result->error, true);
                } else {
                    if (!result->currentModel.empty())
                        result->text.append(" Active model: ").append(result->currentModel);
                    showChatAgentTestStatus(result->text);
                }
            }
        }
        const bool confirming = !confirmation.empty();
        Box *visible = confirming ? confirmPanel : panel;
        const bool showing = !mode.empty() || confirming;
        const std::string &dialog = confirming ? confirmation : mode;
        if (showing && visible) {
            const bool summary = !confirming && mode == "chat-summary";
            const bool summaryLoading = summary && chatSummaryStage == ChatSummaryStage::Loading;
            const bool summaryFailed = summary && chatSummaryStage == ChatSummaryStage::Failed;
            const float preferredWidth = confirming                                        ? 540.f
                                         : mode == "settings"                              ? 1000.f
                                         : summaryLoading || mode == "chat-summary-topic"  ? 460.f
                                         : summaryFailed                                  ? 480.f
                                         : summary                                        ? 640.f
                                                                                          : 630.f;
            const float preferredHeight = confirming                 ? 250.f
                                          : mode == "settings"       ? 720.f
                                          : setupOpen()              ? 500.f
                                          : mode == "whois"          ? 720.f
                                          : mode == "channel-tools" || mode == "dcc" ? 720.f
                                          : mode == "channel-directory" ? 620.f
                                          : mode == "search"         ? 270.f
                                          : mode == "chat-summary-topic" ? 240.f
                                          : mode == "status-details" ? 300.f
                                          : summary ? (summaryLoading ? 168.f : summaryFailed ? 245.f : 440.f) +
                                                          (chatSummaryFocused ? 40.f : 0.f)
                                                    : 400.f;
            const float w = std::min(preferredWidth * zoom, std::max(0.f, width - 24.f));
            const float verticalMargin = !confirming && mode == "whois" ? 48.f * zoom : 24.f;
            const float h =
                std::min(preferredHeight * zoom, std::max(0.f, height - verticalMargin));
            const float x = (width - w) * .5f, y = (height - h) * .5f;
            if (summary) {
                if (chatSummarySpinner) {
                    const bool motion =
                        !model.settings.reducedMotion && model.settings.fx != FxLevel::Off;
                    chatSummarySpinner->setSpinnerSize(16.f * zoom);
                    setSummaryVisible(*chatSummarySpinner, motion);
                    if (motion)
                        chatSummarySpinner->start();
                    else
                        chatSummarySpinner->stop();
                }
                if (chatSummaryResult) {
                    const float reserved =
                        (summaryFailed ? 184.f : 168.f) + (chatSummaryFocused ? 40.f : 0.f);
                    chatSummaryResult->setSize(chatSummaryResult->width(),
                                               std::max(48.f * zoom, h - reserved * zoom));
                }
            }
            visible->setPosition(x, y);
            visible->setSize(w, h);
            (confirming ? confirmChrome : chrome)->setSize(w, h);
            if (!confirming && mode == "settings" && navigation && categoryPicker) {
                const bool compact = w < 760.f * zoom || h < 440.f * zoom;
                bool focusInNavigation = false, focusInPicker = false;
                if (dispatcher)
                    for (Node *node = dispatcher->focusedArea(); node; node = node->parent()) {
                        focusInNavigation |= node == navigation;
                        focusInPicker |= node == categoryPicker;
                    }
                chrome->setPadding((compact ? 8.f : 12.f) * zoom);
                chrome->setGap((compact ? 6.f : 8.f) * zoom);
                navigation->setVisible(!compact);
                categoryPicker->setVisible(compact);
                navigation->setParticipatesInLayout(!compact);
                categoryPicker->setParticipatesInLayout(compact);
                updateSettingsHeader();
                if (dispatcher && compact && focusInNavigation)
                    dispatcher->setFocus(dispatcher->firstTabFocusUnder(categoryPicker));
                else if (dispatcher && !compact && focusInPicker)
                    dispatcher->setFocus(categoryNavigation->focusArea());
            }
            if (!mode.starts_with("chat-summary") &&
                (geometryX != x || geometryY != y || geometryWidth != w || geometryHeight != h)) {
                geometryX = x;
                geometryY = y;
                geometryWidth = w;
                geometryHeight = h;
                char rectangle[128];
                std::snprintf(rectangle, sizeof(rectangle), "%.3f %.3f %.3f %.3f", double(x),
                              double(y), double(w), double(h));
                if (!setupOpen() && lastGeometry != rectangle) {
                    lastGeometry = rectangle;
                    model.settings.workspace["native_dialog_rect"] = lastGeometry;
                }
            }
        }
        if (!setupOpen() && !mode.starts_with("chat-summary") && lastDialog != dialog) {
            lastDialog = dialog;
            model.settings.workspace["native_dialog"] = dialog;
        }
    }
};

Dialogs::Dialogs(Model &model, std::function<void(std::string)> execute)
    : impl_(std::make_unique<Impl>(*this, model, std::move(execute))) {}
Dialogs::~Dialogs() {
    impl_->stopOpening();
    if (impl_->dispatcher)
        impl_->dispatcher->setFocus(nullptr);
    while (!children().empty())
        removeChild(children().back().get());
}
void Dialogs::open(std::string_view name) { impl_->open(name); }
std::vector<Dialogs::SettingMatch> Dialogs::matchSettings(std::span<const std::string_view> terms) {
    return impl_->matchSettings(terms);
}
void Dialogs::openSetting(std::string_view id) { impl_->openSetting(id); }
void Dialogs::showChatSummaryTopic(std::string_view conversation,
                                   std::function<void(std::string)> submit) {
    impl_->showChatSummaryTopic(conversation, std::move(submit));
}
void Dialogs::showChatSummary(std::string_view conversation, std::string_view topic) {
    impl_->showChatSummary(conversation, topic);
}
void Dialogs::setChatSummaryMessageCount(std::size_t count) {
    impl_->setChatSummaryMessageCount(count);
}
void Dialogs::finishChatSummary(std::string text, bool error) {
    impl_->finishChatSummary(text, error);
}
bool Dialogs::chatSummaryOpen() const { return impl_->mode == "chat-summary"; }
bool Dialogs::moderationAllowed(const Model &model, std::string_view buffer,
                                std::string_view nick) {
    const auto source = model.buffers.find(std::string(buffer));
    if (source == model.buffers.end() || source->second.kind != "channel" ||
        !source->second.joined || nick.empty())
        return false;
    const auto runtime = model.networks.find(source->second.server);
    if (runtime == model.networks.end() || runtime->second.state != "Ready" ||
        runtime->second.nick.empty())
        return false;
    const auto &network = runtime->second;
    bool member = false, authorized = false;
    const auto target = irc::casefold(nick, network.caseMapping);
    const auto ownNick = irc::casefold(network.nick, network.caseMapping);
    for (const auto &entry : source->second.nicks) {
        const auto folded = irc::casefold(entry.name, network.caseMapping);
        member |= folded == target;
        if (folded == ownNick)
            authorized = channelHasPrivilege(network, entry, 'o');
    }
    return member && authorized;
}

void Dialogs::moderate(std::string_view buffer, std::string_view nick, std::string_view operation) {
    auto &s = *impl_;
    if (!moderationAllowed(s.model, buffer, nick))
        return;
    const auto &source = s.model.buffers.at(std::string(buffer));
    const auto &network = s.model.networks.at(source.server);
    if (operation.size() == 2 && (operation.front() == '+' || operation.front() == '-')) {
        const char status = operation.back();
        if ((status != 'o' && status != 'h' && status != 'v') ||
            !channelStatusSupported(network, status))
            return;
        const std::string origin(buffer), target(nick), change(operation), server(source.server);
        const auto generation = network.sessionGeneration;
        const auto *member = Impl::currentMember(s.model, buffer, nick);
        const auto account = member->account;
        const auto arrived = member->arrived;
        auto submit = [this, origin, target, change, server, generation, account, arrived] {
            auto &s = *impl_;
            const auto *member = Impl::currentMember(s.model, origin, target);
            if (!member || member->account != account || member->arrived != arrived) {
                s.model.status = "Channel privilege request canceled: selected membership changed.";
                return;
            }
            if (!moderationAllowed(s.model, origin, target) ||
                s.model.buffers.at(origin).server != server ||
                s.model.networks.at(server).sessionGeneration != generation ||
                !channelStatusSupported(s.model.networks.at(server), change.back()))
                return;
            s.model.actions.push_back(
                {"command",
                 origin,
                 "/mode " + s.model.buffers.at(origin).target + " " + change + " " + target,
                 {}});
        };
        if (status == 'v')
            submit();
        else
            s.confirm("channel-status", "Change channel privilege?",
                      source.target + "\nExact target: " + target + "\nMode: " + change +
                          "\nThe server decides whether this request is allowed.",
                      "Confirm", std::move(submit));
        return;
    }
    if (operation != "kick" && operation != "ban" && operation != "kickban" &&
        operation != "quiet" && operation != "unquiet")
        return;
    if ((operation == "quiet" || operation == "unquiet") &&
        (channelModeGroup(network, 'q') != 0 || channelStatusSupported(network, 'q')))
        return;
    s.moderationBuffer = buffer;
    s.moderationServer = source.server;
    s.moderationGeneration = network.sessionGeneration;
    const auto *member = Impl::currentMember(s.model, buffer, nick);
    s.moderationAccount = member->account;
    s.moderationArrived = member->arrived;
    s.moderationNick = nick;
    s.moderationOperation = operation;
    s.moderationMask.clear();
    s.kickReason.clear();
    s.beginPanel("moderation",
                 operation == "kickban" ? "Ban and kick"
                 : operation == "kick"  ? "Kick member"
                 : operation == "ban"   ? "Ban member"
                 : operation == "quiet" ? "Quiet member"
                                        : "Unquiet member",
                 false);
    s.rebuildPage();
}
void Dialogs::remapBuffer(std::string_view oldId, std::string_view newId) {
    auto &s = *impl_;
    for (auto *key : {&s.returnFocus.key, &s.returnFocus.fallbackKey})
        if (*key)
            ui_logic::remapBufferFocusKey(**key, oldId, newId);
    if (s.searchBuffer == oldId)
        s.searchBuffer = newId;
    if (s.topicBuffer == oldId)
        s.topicBuffer = newId;
    if (s.mode == "sidebar-category" && !s.renamingCategory && s.categoryTarget == oldId)
        s.categoryTarget = newId;
    if (s.mode == "topic" && s.topicTitle && s.topicBuffer == newId) {
        const auto found = s.model.buffers.find(s.topicBuffer);
        if (found != s.model.buffers.end())
            s.topicTitle->setText((found->second.kind == "server" ? std::string("Server log")
                                                                  : found->second.target) +
                                  " · " +
                                  std::string(serverDisplayName(s.model, found->second.server)));
    }
}
void Dialogs::remapPane(std::uint64_t oldId, std::uint64_t newId) {
    for (auto *key : {&impl_->returnFocus.key, &impl_->returnFocus.fallbackKey})
        if (*key)
            ui_logic::remapPaneFocusKey(**key, oldId, newId);
}
void Dialogs::dismiss() { impl_->dismiss(); }
bool Dialogs::active() const { return !impl_->mode.empty() || !impl_->confirmation.empty(); }
bool Dialogs::settingsOpen() const {
    return impl_->mode == "settings" && impl_->confirmation.empty();
}
void Dialogs::sync(float width, float height, float scale) { impl_->sync(width, height, scale); }
void Dialogs::setInputDispatcher(InputDispatcher &dispatcher) {
    impl_->dispatcher = &dispatcher;
    if (active())
        impl_->focusFirst();
}
bool Dialogs::handleKey(const InputArea::KeyData &key) {
    if (!active() || !key.pressed || key.preedit)
        return false;
    if (impl_->recordingButton) {
        impl_->recordKey(key);
        return true;
    }
    if (settingsOpen() && impl_->dispatcher && impl_->categoryNavigation &&
        impl_->dispatcher->focusedArea() == impl_->categoryNavigation->focusArea() &&
        emacsListStep(key.sym, key.modifiers)) {
        impl_->categoryNavigation->focusArea()->dispatchKey(key.sym, key.utf32, key.modifiers,
                                                            key.pressed, key.preedit);
        return true;
    }
    const bool control =
        (key.modifiers & (KeyMod::Ctrl | KeyMod::Alt | KeyMod::Super | KeyMod::Shift)) ==
        KeyMod::Ctrl;
    const bool controlG = control && (key.sym == XKB_KEY_g || key.sym == XKB_KEY_G);
    if (settingsOpen() && impl_->confirmation.empty() && impl_->dispatcher) {
        auto *search = impl_->settingsSearch->inputArea();
        auto *focused = impl_->dispatcher->focusedArea();
        if (control && (key.sym == XKB_KEY_f || key.sym == XKB_KEY_F)) {
            impl_->dispatcher->setFocus(search);
            return true;
        }
        if (!impl_->settingsSearch->value().empty() && (key.sym == XKB_KEY_Escape || controlG)) {
            impl_->clearSettingsSearch();
            impl_->dispatcher->setFocus(search);
            return true;
        }
        if (impl_->searchingSettings &&
            (focused == search ||
             (!impl_->rankedTargets.empty() &&
              focused == impl_->resultRows[impl_->selectedResult]->inputArea()))) {
            if (impl_->moveSettingsResult(key.sym, key.modifiers))
                return true;
            if (!key.modifiers && (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_KP_Enter)) {
                impl_->jumpToSetting(impl_->selectedResult);
                return true;
            }
        }
    }
    if (key.sym == XKB_KEY_Escape || controlG) {
        dismiss();
        return true;
    }
    if (key.sym == XKB_KEY_Tab || key.sym == XKB_KEY_ISO_Left_Tab) {
        if (impl_->dispatcher) {
            impl_->dispatcher->cycleTabFocusInSubtree(this, key.sym == XKB_KEY_ISO_Left_Tab ||
                                                                (key.modifiers & KeyMod::Shift));
            if (impl_->scroll && impl_->confirmation.empty())
                for (Node *node = impl_->dispatcher->focusedArea(); node; node = node->parent())
                    if (node == impl_->scroll || node == impl_->settingsResults) {
                        static_cast<ScrollView *>(node)->requestScrollIntoView(
                            impl_->dispatcher->focusedArea());
                        break;
                    }
        }
        return true;
    }
    return false;
}
} // namespace blast
