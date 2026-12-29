#include "buffer_chrome.hpp"
#include "../model.hpp"
#include "../render/graphics.hpp"
#include "../theme/theme.hpp"
#include "channel_avatar.hpp"
#include "irc_format.hpp"
#include "presentation.hpp"
#include "ui.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <core/input/key_modifiers.h>
#include <map>
#include <render/animation/animation_manager.h>
#include <render/animation/motion_service.h>
#include <render/core/renderer.h>
#include <render/scene/input_dispatcher.h>
#include <string>
#include <ui/builders.h>
#include <ui/controls/button.h>
#include <ui/controls/glyph.h>
#include <ui/controls/input.h>
#include <ui/controls/spinner.h>
#include <utility>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace blast {
namespace {
void place(Node &node, float x, float y, float width, float height) {
    node.setPosition(x, y);
    node.setSize(std::max(0.f, width), std::max(0.f, height));
}
float hitExtent(float scale) { return std::max(32.f, 32 * scale); }
void labelStyle(Label &label, float size, Color ink, FontWeight minimum = FontWeight::Thin) {
    const auto &font = themeMessageFont();
    if (label.font().family != font.family)
        label.setFontFamily(font.family);
    if (label.font().features != font.features)
        label.setFontFeatures(font.features);
    const auto weight = std::max(font.weight, minimum);
    if (label.font().weight != weight)
        label.setFontWeight(weight);
    label.setFontSize(size);
    label.setColor(ink);
    label.setBaselineMode(LabelBaselineMode::TextFixedHeight);
}
void placeLabel(Label &label, Renderer &renderer, float x, float y, float width, float height) {
    label.setMaxWidth(std::max(1.f, width));
    label.measure(renderer);
    label.setPosition(x, y + (height - label.height()) / 2);
}
class ChromeButton final : public InputArea {
  public:
    ChromeButton(std::string_view icon,
                 std::function<void(Node &, std::optional<PointerData>)> activate)
        : activate_(std::move(activate)) {
        setFocusable(true);
        background_ = static_cast<Box *>(addChild(std::make_unique<Box>()));
        background_->setHitTestVisible(false);
        icon_ = static_cast<LucideIcon *>(addChild(std::make_unique<LucideIcon>(icon, 18)));
        icon_->setHitTestVisible(false);
        setOnClick([this](const PointerData &pointer) { activate_(*this, pointer); });
        setOnKeyDown([this](const KeyData &key) {
            if (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_KP_Enter ||
                key.sym == XKB_KEY_space)
                activate_(*this, std::nullopt);
        });
        setOnEnter([this](const PointerData &) { style(); });
        setOnLeave([this] { style(); });
        setOnPress([this](const PointerData &) { style(); });
        setOnFocusGain([this] { style(); });
        setOnFocusLoss([this] { style(); });
    }
    void sync(float scale, Color backdrop, bool selected = false) {
        scale_ = scale;
        backdrop_ = backdrop;
        selected_ = selected;
        style();
    }
    void hint(std::string_view value) {
        if (hint_ != value) {
            hint_ = value;
            setTooltip(hint_);
        }
    }

  protected:
    void doLayout(Renderer &renderer) override {
        place(*background_, 0, 0, width(), height());
        const float extent = std::min({18 * scale_, width(), height()});
        place(*icon_, (width() - extent) / 2, (height() - extent) / 2, extent, extent);
        InputArea::doLayout(renderer);
    }

  private:
    void style() {
        const bool primary = selected_ || pressed();
        const bool hover = hovered() && !primary;
        const auto fill = primary ? themeSurfaceColor("primary_container")
                          : hover ? themeSurfaceColor("hover")
                                  : Color{0, 0, 0, 0};
        background_->setFill(fill);
        background_->setRadius(themeCornerRadius());
        if (focused())
            background_->setBorder(themeForegroundColor("secondary"), std::max(1.f, scale_));
        else
            background_->clearBorder();
        const auto role = hover ? "on_hover" : primary ? "on_primary_container" : "on_surface";
        icon_->setColor(
            themePairedForeground(lerpColor(backdrop_, fill, fill.a), themeForegroundColor(role)));
    }
    Box *background_;
    LucideIcon *icon_;
    std::function<void(Node &, std::optional<PointerData>)> activate_;
    std::string hint_;
    float scale_ = 1;
    Color backdrop_{};
    bool selected_ = false;
};
} // namespace

struct BufferTitleLine::Impl {
    BufferTitleLine &owner;
    Model &model;
    BufferChromeCallbacks callbacks;
    InputDispatcher *dispatcher = nullptr;
    InputArea *identity;
    Box *avatarBackground;
    Image *avatarImage;
    Label *avatarInitials;
    NativeAvatarLabelPlacement avatarInitialsPlacement;
    Label *title, *network;
    InputArea *historyArea;
    Glyph *historyIcon;
    Label *historyStatus;
    Spinner *historySpinner;
    HistorySyncState historySync = HistorySyncState::Idle;
    MentionNavigation mentions;
    InputArea *mentionBar;
    Box *mentionSurface;
    std::array<Button *, 3> mentionButtons{};
    static constexpr std::array<std::string_view, 3> mentionActions{"mention-older", "mention-read",
                                                                    "mention-newer"};
    std::array<ChromeButton *, 3> tools{};
    ChromeButton *topic, *summary;
    std::uint64_t pane = 0;
    float scale = 1;
    bool compact = false, active = false;
    SidebarMode navigationMode = SidebarMode::Expanded;
    bool hasConversation = false, archive = false, channel = false, canSummarize = false;
    bool hiddenTools = false;
    float measuredScale = 0, measuredRenderScale = 0;
    std::uint64_t measuredGeneration = 0;
    TextFont measuredFont;
    float titleNaturalWidth = 0, readableTitleWidth = 0, minimumTitleWidth = 0;
    float networkNaturalWidth = 0, minimumNetworkWidth = 0;
    SidebarMode cachedPeoplePreferred = SidebarMode::Hidden;
    SidebarMode cachedPeopleEffective = SidebarMode::Hidden;
    std::string cachedBuffer, cachedTitle, cachedNetwork, cachedSearchOrigin, cachedTopic, tooltip;
    std::string avatarSource, loadedAvatarSource;
    int loadedAvatarSize = 0;
    std::map<std::string, std::string> bindings;

    Impl(BufferTitleLine &node, Model &state, BufferChromeCallbacks actions)
        : owner(node), model(state), callbacks(std::move(actions)) {
        owner.setClipChildren(true);
        identity = static_cast<InputArea *>(owner.addChild(std::make_unique<InputArea>()));
        identity->setFocusable(false);
        identity->setTabStop(false);
        identity->setFocusOnPointerPress(false);
        identity->setClipChildren(true);
        avatarBackground = static_cast<Box *>(identity->addChild(std::make_unique<Box>()));
        avatarBackground->setHitTestVisible(false);
        avatarImage = static_cast<Image *>(identity->addChild(std::make_unique<Image>()));
        avatarImage->setFit(ImageFit::Cover);
        avatarImage->setHitTestVisible(false);
        avatarImage->setVisible(false);
        avatarInitials = static_cast<Label *>(identity->addChild(ui::label({.text = ""})));
        avatarInitials->setUseMarkup(false);
        avatarInitials->setMaxLines(1);
        avatarInitials->setHitTestVisible(false);
        title = static_cast<Label *>(identity->addChild(ui::label({.text = "Conversation"})));
        network = static_cast<Label *>(identity->addChild(ui::label({.text = ""})));
        for (auto *label : {title, network}) {
            label->setMaxLines(1);
            label->setEllipsize(TextEllipsize::End);
            label->setUseMarkup(false);
            label->setHitTestVisible(false);
        }
        network->setFocusable(false);
        network->setTabStop(false);
        network->setAcceptedButtons(0);
        historyArea = static_cast<InputArea *>(owner.addChild(std::make_unique<InputArea>()));
        historyArea->setFocusable(false);
        historyArea->setTabStop(false);
        historyArea->setAcceptedButtons(0);
        historyArea->setVisible(false);
        historyStatus = static_cast<Label *>(historyArea->addChild(ui::label({.text = ""})));
        historyStatus->setUseMarkup(false);
        historyStatus->setMaxLines(1);
        historyStatus->setEllipsize(TextEllipsize::End);
        historyStatus->setHitTestVisible(false);
        historyStatus->setVisible(false);
        historyIcon = static_cast<Glyph *>(historyArea->addChild(std::make_unique<Glyph>()));
        historyIcon->setGlyph("history");
        historyIcon->setHitTestVisible(false);
        historySpinner = static_cast<Spinner *>(historyArea->addChild(std::make_unique<Spinner>()));
        historySpinner->setHitTestVisible(false);
        historySpinner->setVisible(false);
        // Disabled arrows have no hit target. Consume their presses here so they
        // cannot become background clicks that clear composer focus and preedit.
        mentionBar = static_cast<InputArea *>(owner.addChild(std::make_unique<InputArea>()));
        mentionBar->setFocusable(false);
        mentionBar->setTabStop(false);
        mentionBar->setFocusOnPointerPress(false);
        mentionBar->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT}));
        mentionBar->setVisible(false);
        mentionSurface = static_cast<Box *>(mentionBar->addChild(std::make_unique<Box>()));
        mentionSurface->setHitTestVisible(false);
        constexpr std::array<std::string_view, 3> hints{
            "Older mention", "Mark this conversation read (including all mentions)",
            "Newer mention"};
        for (size_t i = 0; i < mentionButtons.size(); ++i) {
            auto button = std::make_unique<Button>();
            button->setText(i == 0 ? "↑" : i == 2 ? "↓" : "0");
            button->setPadding(0);
            button->setVariant(ButtonVariant::Ghost);
            button->setTooltip(hints[i]);
            button->inputArea()->setFocusOnPointerPress(false);
            button->setOnClick([this, i] { callbacks.command(pane, mentionActions[i]); });
            mentionButtons[i] = static_cast<Button *>(mentionBar->addChild(std::move(button)));
        }
        constexpr std::array<std::string_view, 3> icons = {"users", "search", "ellipsis"};
        for (std::size_t i = 0; i < tools.size(); ++i) {
            auto tool = std::make_unique<ChromeButton>(
                icons[i], [this, i](Node &anchor, std::optional<InputArea::PointerData> pointer) {
                    if (i == 0)
                        callbacks.command(pane, "toggle-people");
                    else if (i == 1)
                        callbacks.command(pane, cachedBuffer == GlobalMentionsBufferId ? "activity-filter"
                                                : cachedBuffer == GlobalSearchBufferId ||
                                                          cachedBuffer == BookmarksBufferId
                                                    ? "global-search" : "search");
                    else
                        callbacks.paneMenu(pane, anchor, hiddenTools, pointer);
                });
            // More also hosts mention navigation at narrow widths. Like the direct
            // controls, opening it by pointer must not end composer preedit.
            if (i == 0 || i == 2)
                tool->setFocusOnPointerPress(false);
            tools[i] = static_cast<ChromeButton *>(owner.addChild(std::move(tool)));
        }
        topic = static_cast<ChromeButton *>(owner.addChild(std::make_unique<ChromeButton>(
            "info", [this](Node &anchor, std::optional<InputArea::PointerData> pointer) {
                callbacks.topic(pane, anchor, pointer);
            })));
        topic->hint("Channel topic");
        summary = static_cast<ChromeButton *>(owner.addChild(std::make_unique<ChromeButton>(
            "bot", [this](Node &anchor, std::optional<InputArea::PointerData> pointer) {
                if (pointer && pointer->button == BTN_RIGHT)
                    callbacks.summaryMenu(pane, anchor, *pointer);
                else
                    callbacks.command(pane, "summarize-chat");
            })));
        summary->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT, BTN_RIGHT}));
        summary->hint("Summarize recent messages\nRight-click for topic and message count");
        summary->setFocusOnPointerPress(false);
        summary->setVisible(false);
        summary->setExcludeSubtreeFromTabOrder(true);
    }
    void sync(const PaneState &state, bool focused, float userScale, SidebarMode peopleEffective,
              SidebarMode navigationEffective) {
        const bool changedPane = pane != state.id;
        pane = state.id;
        active = focused;
        if (scale != userScale || navigationMode != navigationEffective) {
            scale = userScale;
            navigationMode = navigationEffective;
            owner.markLayoutDirty();
        }
        if (changedPane) {
            for (std::size_t i = 0; i < tools.size(); ++i)
                tools[i]->setTabFocusKey("buffer-tool:" + std::to_string(pane) + ":" +
                                         std::to_string(i));
            topic->setTabFocusKey("buffer-tool:" + std::to_string(pane) + ":topic");
            summary->setTabFocusKey("buffer-tool:" + std::to_string(pane) + ":summary");
            for (size_t i = 0; i < mentionButtons.size(); ++i)
                mentionButtons[i]->inputArea()->setTabFocusKey(
                    "transcript:" + std::to_string(pane) + ":" + std::string(mentionActions[i]));
        }
        const auto found = model.buffers.find(state.buffer);
        const auto *buffer = found == model.buffers.end() ? nullptr : &found->second;
        const bool summaryBuffer = buffer && buffer->kind == "summary";
        if (hasConversation != (buffer != nullptr) || archive != summaryBuffer) {
            hasConversation = buffer != nullptr;
            archive = summaryBuffer;
            owner.markLayoutDirty();
        }
        const auto nextHistorySync = buffer ? buffer->initialHistorySync : HistorySyncState::Idle;
        if (historySync != nextHistorySync) {
            historySync = nextHistorySync;
            historyStatus->setText(historySync == HistorySyncState::Queued ? "Waiting for history"
                                                                           : "Syncing history");
            historyArea->setTooltip(historyStatus->text());
            owner.markLayoutDirty();
        }
        const bool loadingHistory = historySync == HistorySyncState::Loading;
        historySpinner->setVisible(loadingHistory);
        historyIcon->setVisible(!loadingHistory);
        const auto backdrop = themeConversationBackdrop();
        const auto statusInk =
            themePairedForeground(backdrop, themeForegroundColor("on_surface_variant"));
        historyIcon->setColor(statusInk);
        historyIcon->setGlyphSize(12 * scale);
        bool paneVisible = true;
        for (const Node *node = &owner; node && paneVisible; node = node->parent())
            paneVisible = node->visible();
        if (loadingHistory && paneVisible && !model.settings.reducedMotion &&
            model.settings.fx != FxLevel::Off)
            historySpinner->start();
        else
            historySpinner->stop();
        historySpinner->setColor(statusInk);
        historySpinner->setSpinnerSize(12 * scale);
        labelStyle(*historyStatus, 11 * scale, statusInk);
        const bool nextChannel = buffer && buffer->kind == "channel";
        const bool query = buffer && buffer->kind == "query";
        const bool nextCanSummarize =
            (nextChannel || query) && !model.settings.chatSummary.command.empty();
        if (canSummarize != nextCanSummarize) {
            canSummarize = nextCanSummarize;
            owner.markLayoutDirty();
        }
        const bool serverLog = buffer && buffer->kind == "server";
        const bool changedSource =
            changedPane || cachedBuffer != state.buffer || channel != nextChannel;
        if (changedSource)
            owner.setMentions({});
        cachedBuffer = state.buffer;
        if (channel != nextChannel) {
            channel = nextChannel;
            owner.markLayoutDirty();
        }
        const bool mentions = buffer && buffer->kind == "mentions";
        const bool search = buffer && buffer->kind == "search";
        const std::string_view name =
            !buffer     ? std::string_view("Conversation")
            : mentions  ? std::string_view("Mentions")
            : serverLog ? std::string_view("Server log")
            : search    ? (buffer->title.empty() ? std::string_view("Search")
                                                 : std::string_view(buffer->title))
            : query && !buffer->profileName.empty() ? std::string_view(buffer->profileName)
                        : std::string_view(buffer->target);
        const std::string_view server = (mentions || (search && buffer->server.empty()))
                                            ? std::string_view("All networks")
                                        : buffer && !summaryBuffer
                                            ? serverDisplayName(model, buffer->server)
                                            : "";
        std::string_view searchOrigin;
        if (search && !buffer->searchSource.empty()) {
            if (const auto source = model.buffers.find(buffer->searchSource);
                source != model.buffers.end() && source->second.server == buffer->server) {
                if (source->second.kind == "server")
                    searchOrigin = "Server log";
                else if (source->second.kind == "channel" || source->second.kind == "query")
                    searchOrigin = source->second.target;
            }
        }
        if (query)
            searchOrigin = peerPresenceLabel(buffer->peerPresence);
        const std::string_view description =
            nextChannel ? std::string_view(buffer->topic) : std::string_view{};
        const bool changedIdentity = cachedTitle != name || cachedNetwork != server ||
                                     cachedSearchOrigin != searchOrigin ||
                                     cachedTopic != description || changedSource;
        if (changedIdentity) {
            cachedTitle = name;
            cachedNetwork = server;
            cachedSearchOrigin = searchOrigin;
            cachedTopic = description;
            measuredScale = 0;
            title->setText(name);
            std::string context;
            if (!cachedSearchOrigin.empty())
                context.append("· ").append(cachedSearchOrigin);
            if (!cachedNetwork.empty())
                context.append(context.empty() ? "· " : " · ").append(cachedNetwork);
            network->setText(context);
            avatarInitials->setText(nativeAvatarInitials(cachedTitle, channel));
            owner.markLayoutDirty();
            tooltip = cachedTitle;
            if (query && cachedTitle != buffer->target)
                tooltip.append("\n").append(buffer->target);
            if (!cachedSearchOrigin.empty())
                tooltip.append("\n").append(cachedSearchOrigin);
            if (!cachedNetwork.empty())
                tooltip += "\n" + cachedNetwork;
            if (!cachedTopic.empty())
                tooltip += "\n" + cachedTopic;
            identity->setTooltip(tooltip);
        }
        const std::string_view nextAvatarSource =
            navigationMode != SidebarMode::Expanded && (nextChannel || query) &&
                    model.settings.avatars
                ? std::string_view(buffer->avatarPath)
                : std::string_view{};
        if (changedSource || avatarSource != nextAvatarSource) {
            avatarSource.assign(nextAvatarSource);
            loadedAvatarSize = 0;
            avatarImage->setVisible(false);
            owner.markLayoutDirty();
        }
        const auto chipFill = themeSurfaceColor("surface_container_high");
        const auto chipBackdrop = lerpColor(backdrop, chipFill, chipFill.a);
        const auto chipInk =
            themePairedForeground(chipBackdrop, themeForegroundColor("on_surface_variant"));
        labelStyle(*avatarInitials, 13 * scale, chipInk, FontWeight::SemiBold);
        avatarBackground->setFill(chipFill);
        const auto titleInk = themePairedForeground(backdrop, themeForegroundColor("on_surface"));
        labelStyle(*title, 14 * scale, active ? titleInk : statusInk, FontWeight::SemiBold);
        const auto networkInk =
            statusInk == titleInk
                ? themePairedForeground(backdrop, lerpColor(titleInk, backdrop, .18f))
                : statusInk;
        labelStyle(*network, 11 * scale, networkInk);
        for (std::size_t i = 0; i < tools.size(); ++i)
            tools[i]->sync(scale, backdrop, i == 0 && peopleEffective != SidebarMode::Hidden);
        topic->sync(scale, backdrop);
        if (canSummarize)
            summary->sync(scale, backdrop);
        const bool hintsChanged =
            bindings != model.settings.bindings || changedIdentity || !tools[0]->hasTooltip();
        if (hintsChanged) {
            bindings = model.settings.bindings;
            tools[1]->hint(mentions ? "Filter activity" : search && buffer->server.empty()
                                                     ? "Global history search"
                                                     : commandLabel(model, "Search conversation", "search"));
            tools[2]->hint("More conversation actions\n" + tooltip);
        }
        if (hintsChanged || cachedPeoplePreferred != model.settings.peopleMode ||
            cachedPeopleEffective != peopleEffective) {
            cachedPeoplePreferred = model.settings.peopleMode;
            cachedPeopleEffective = peopleEffective;
            tools[0]->hint(commandLabel(
                model, sidebarModeToggleLabel("People", cachedPeoplePreferred, peopleEffective),
                "toggle-people"));
        }
    }
    float desiredHeight(Renderer &renderer, bool shortTitle) const {
        const float identityHeight =
            std::max(24 * scale, renderer.fontRowExtent(14 * scale, title->font()));
        return std::max(hitExtent(scale) + (shortTitle ? 0.f : 2 * scale),
                        identityHeight + 4 * scale);
    }
    void layout(Renderer &renderer) {
        const float gap = 6 * scale, extent = hitExtent(scale), avatarExtent = 24 * scale;
        const float chromeHeight = owner.height();
        if (measuredScale != scale || measuredRenderScale != renderer.renderScale() ||
            measuredGeneration != renderer.textMetricsGeneration() ||
            measuredFont != themeMessageFont()) {
            measuredScale = scale;
            measuredRenderScale = renderer.renderScale();
            measuredGeneration = renderer.textMetricsGeneration();
            measuredFont = themeMessageFont();
            titleNaturalWidth =
                std::ceil(renderer.measureText(cachedTitle, 14 * scale, title->font()).width);
            // Use the existing fallback title as a readable-name budget, not a viewport breakpoint.
            readableTitleWidth =
                std::min(titleNaturalWidth,
                         renderer.measureText("Conversation", 14 * scale, title->font()).width);
            minimumTitleWidth = std::min(
                titleNaturalWidth,
                std::ceil(
                    renderer.measureText(channel ? "#M…" : "M…", 14 * scale, title->font()).width));
            networkNaturalWidth =
                std::ceil(renderer.measureText(network->text(), 11 * scale, network->font()).width);
            minimumNetworkWidth = std::min(
                networkNaturalWidth,
                std::ceil(renderer.measureText("· M…", 11 * scale, network->font()).width));
        }
        const float padding = std::min((compact ? 8.f : 12.f) * scale, owner.width() / 4);
        const float available = std::max(0.f, owner.width() - 2 * padding);
        const auto controlsWidth = [&](int count) { return count * extent + (count - 1) * gap; };
        const bool showSummary =
            canSummarize && available - controlsWidth(2) - gap >= readableTitleWidth;
        const int baseCount = 1 + int(showSummary);
        const bool searchable = hasConversation && !archive;
        const int fullCount = baseCount + (channel ? 3 : searchable ? 1 : 0);
        const bool showSearch =
            searchable && available - controlsWidth(fullCount) - gap >= readableTitleWidth;
        const int searchCount = baseCount + int(showSearch);
        const bool showPeople =
            channel && available - controlsWidth(searchCount + 1) - gap >= minimumTitleWidth;
        const bool showTopic =
            showPeople && available - controlsWidth(searchCount + 2) - gap >= minimumTitleWidth;
        hiddenTools = searchable && !showSearch;
        const std::array<bool, 3> visible{showPeople, showSearch, true};
        const int count = searchCount + int(showPeople) + int(showTopic);
        const float controlExtent = std::min(extent, available);
        const float reserved = count == 1 ? controlExtent : controlsWidth(count);
        // Reserve only header space. The transcript never changes size when mentions arrive.
        float leftBudget = std::max(0.f, available - reserved - gap);
        const auto countLabel = mentionButtons[1]->label();
        const float countWidth =
            mentions.count
                ? std::max(extent, std::ceil(renderer
                                                 .measureText(countLabel->text(), 14 * scale,
                                                              themeMessageFont())
                                                 .width) +
                                       12 * scale)
                : 0;
        const float barWidth = 2 * extent + countWidth;
        const float titleReserve =
            readableTitleWidth +
            (navigationMode == SidebarMode::Expanded ? 0 : avatarExtent + gap) +
            (historySync == HistorySyncState::Idle ? 0 : 12 * scale + gap);
        const bool direct =
            mentions.count && chromeHeight >= extent && leftBudget >= titleReserve + gap + barWidth;
        const bool moveMentionFocus =
            !direct && std::ranges::any_of(mentionButtons, [](const auto *button) {
                return button->inputArea()->focused();
            });
        if (!direct && mentionBar->visible())
            for (auto *button : mentionButtons)
                button->inputArea()->dispatchCancel();
        showConversationAffordance(*mentionBar, direct, model.settings);
        mentionBar->setExcludeSubtreeFromTabOrder(!direct);
        if (direct) {
            leftBudget -= gap + barWidth;
            mentionSurface->setFill(themeSurfaceColor("surface_container_high"));
            mentionSurface->setRadius(themeCornerRadius());
            mentionSurface->setSize(barWidth, extent);
            place(*mentionBar, padding + leftBudget + gap, (chromeHeight - extent) / 2, barWidth,
                  extent);
            float offset = 0;
            for (size_t i = 0; i < mentionButtons.size(); ++i) {
                auto &button = *mentionButtons[i];
                const float width = i == 1 ? countWidth : extent;
                button.setFontSize(14 * scale);
                button.label()->setFontFamily(themeMessageFont().family);
                button.label()->setFontFeatures(themeMessageFont().features);
                button.label()->setFontWeight(themeMessageFont().weight);
                button.setControlHeight(extent);
                place(button, offset, 0, width, extent);
                offset += width;
            }
        }
        const float historySpace = leftBudget - minimumTitleWidth - gap;
        const float historyBudget =
            historySync == HistorySyncState::Idle || historySpace < 12 * scale
                ? 0.f
                : std::min(
                      std::ceil(
                          renderer
                              .measureText(historyStatus->text(), 11 * scale, historyStatus->font())
                              .width) +
                          18 * scale,
                      std::clamp(leftBudget - readableTitleWidth - gap, 12 * scale, historySpace));
        const float identityBudget = leftBudget - (historyBudget > 0 ? gap + historyBudget : 0.f);
        historyArea->setVisible(historyBudget > 0);
        if (historyBudget > 0) {
            const float historyX = padding + (identityBudget > 0 ? identityBudget + gap : 0.f);
            place(*historyArea, historyX, 0, historyBudget, chromeHeight);
            place(*historyIcon, 0, (chromeHeight - 12 * scale) / 2, 12 * scale, 12 * scale);
            place(*historySpinner, 0, (chromeHeight - 12 * scale) / 2, 12 * scale, 12 * scale);
            const float textWidth = std::max(0.f, historyBudget - 18 * scale);
            historyStatus->setVisible(textWidth >= 12 * scale);
            placeLabel(*historyStatus, renderer, 18 * scale, 0, textWidth, chromeHeight);
        }
        const bool showIdentity =
            identityBudget > 0 && (hasConversation || navigationMode != SidebarMode::Expanded);
        const bool showAvatar = showIdentity && navigationMode != SidebarMode::Expanded &&
                                identityBudget >= avatarExtent + gap + readableTitleWidth;
        place(*identity, padding, 0, identityBudget, chromeHeight);
        identity->setVisible(showIdentity);
        avatarBackground->setVisible(showAvatar);
        if (showAvatar) {
            const float avatarTop = (chromeHeight - avatarExtent) / 2;
            place(*avatarBackground, 0, avatarTop, avatarExtent, avatarExtent);
            place(*avatarImage, 0, avatarTop, avatarExtent, avatarExtent);
            const float avatarRadius = std::min(themeCornerRadius(), avatarExtent / 2);
            avatarBackground->setRadius(avatarRadius);
            avatarImage->setRadius(avatarRadius);
            const int target =
                std::max(1, int(std::ceil(avatarExtent * std::max(1.f, renderer.renderScale()))));
            if (loadedAvatarSource != avatarSource || loadedAvatarSize != target) {
                loadedAvatarSource = avatarSource;
                loadedAvatarSize = target;
                loadChannelAvatarRaster(*avatarImage, renderer, avatarSource, target);
            }
            if (!avatarImage->hasImage())
                avatarInitialsPlacement.place(*avatarInitials, renderer, 0, avatarTop, avatarExtent,
                                              avatarExtent);
        }
        avatarImage->setVisible(showAvatar && avatarImage->hasImage());
        avatarInitials->setVisible(showAvatar && !avatarImage->hasImage());
        if (showIdentity) {
            const float titleX = showAvatar ? avatarExtent + gap : 0.f;
            const float textBudget = identityBudget - titleX;
            const float titleWidth = std::min(titleNaturalWidth, textBudget);
            placeLabel(*title, renderer, titleX, 0, titleWidth, chromeHeight);
            const float networkLimit = cachedSearchOrigin.empty() ? 120 * scale
                                                                 : networkNaturalWidth;
            const float networkWidth = std::min(
                {networkLimit, networkNaturalWidth, std::max(0.f, textBudget - titleWidth - gap)});
            const bool showNetwork = networkWidth > 0 && networkWidth >= minimumNetworkWidth;
            network->setVisible(showNetwork);
            if (showNetwork)
                placeLabel(*network, renderer, titleX + titleWidth + gap, 0, networkWidth,
                           chromeHeight);
        }
        float x = std::max(0.f, owner.width() - padding - reserved);
        const bool moveToolFocus =
            (!visible[0] && tools[0]->focused()) || (!visible[1] && tools[1]->focused());
        if (!showTopic && topic->visible())
            topic->dispatchCancel();
        const bool moveTopicFocus = !showTopic && topic->focused();
        topic->setVisible(showTopic);
        topic->setExcludeSubtreeFromTabOrder(!showTopic);
        if (!showSummary && summary->visible())
            summary->dispatchCancel();
        const bool moveSummaryFocus = !showSummary && summary->focused();
        summary->setVisible(showSummary);
        summary->setExcludeSubtreeFromTabOrder(!showSummary);
        for (std::size_t i = 0; i < tools.size(); ++i) {
            if (!visible[i] && tools[i]->visible())
                tools[i]->dispatchCancel();
            tools[i]->setVisible(visible[i]);
            tools[i]->setExcludeSubtreeFromTabOrder(!visible[i]);
            if (!visible[i])
                continue;
            if (i == tools.size() - 1 && showSummary) {
                place(*summary, x, (chromeHeight - extent) / 2, extent, extent);
                x += extent + gap;
            }
            place(*tools[i], x, (chromeHeight - extent) / 2, controlExtent, extent);
            x += extent + gap;
            if (i == 0 && showTopic) {
                place(*topic, x, (chromeHeight - extent) / 2, extent, extent);
                x += extent + gap;
            }
        }
        if ((moveToolFocus || moveTopicFocus || moveSummaryFocus || moveMentionFocus) && dispatcher)
            dispatcher->setFocus(tools[2]);
    }
};

BufferTitleLine::BufferTitleLine(Model &model, BufferChromeCallbacks callbacks)
    : impl(std::make_unique<Impl>(*this, model, std::move(callbacks))) {}
BufferTitleLine::~BufferTitleLine() = default;
void BufferTitleLine::sync(const PaneState &pane, bool focused, float scale,
                           SidebarMode peopleEffective, SidebarMode navigationEffective) {
    impl->sync(pane, focused, scale, peopleEffective, navigationEffective);
}
void BufferTitleLine::setCompact(bool compact) {
    if (impl->compact != compact) {
        impl->compact = compact;
        markLayoutDirty();
    }
}
void BufferTitleLine::setMentions(MentionNavigation state) {
    if (impl->mentions == state)
        return;
    impl->mentions = state;
    auto &buttons = impl->mentionButtons;
    buttons[1]->setText(std::to_string(state.count));
    buttons[0]->setEnabled(state.older);
    buttons[2]->setEnabled(state.newer);
    markLayoutDirty();
}
MentionNavigation BufferTitleLine::overflowMentions() const {
    return impl->mentionBar->visible() ? MentionNavigation{} : impl->mentions;
}
void BufferTitleLine::setInputDispatcher(InputDispatcher &dispatcher) {
    impl->dispatcher = &dispatcher;
}
void BufferTitleLine::doLayout(Renderer &renderer) {
    impl->layout(renderer);
    Node::doLayout(renderer);
}
LayoutSize BufferTitleLine::doMeasure(Renderer &renderer, const LayoutConstraints &constraints) {
    return constraints.constrain(
        {constraints.hasMaxWidth ? constraints.maxWidth : 480 * impl->scale,
         impl->desiredHeight(renderer, impl->compact)});
}
void BufferTitleLine::doArrange(Renderer &renderer, const LayoutRect &rect) {
    setPosition(rect.x, rect.y);
    setSize(rect.width, rect.height);
    doLayout(renderer);
}

struct TopicPopover::Impl {
    TopicPopover &owner;
    InputDispatcher *dispatcher = nullptr;
    InputArea *blocker, *panel;
    Box *background;
    Label *title;
    Input *text;
    ChromeButton *close;
    LayoutRect anchor{};
    float scale = 1;
    bool motionEnabled = true;
    std::string appliedFamily, appliedFeatures;
    std::function<void()> dismiss;

    explicit Impl(TopicPopover &view) : owner(view) {
        blocker = static_cast<InputArea *>(owner.addChild(std::make_unique<InputArea>()));
        panel = static_cast<InputArea *>(owner.addChild(std::make_unique<InputArea>()));
        for (auto *area : {blocker, panel}) {
            area->setFocusable(false);
            area->setTabStop(false);
            area->setFocusOnPointerPress(false);
            area->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT, BTN_RIGHT, BTN_MIDDLE}));
            area->setOnAxisHandler([](const auto &) { return true; });
        }
        blocker->setOnClick([this](const auto &) { cancel(); });
        panel->setClipChildren(true);
        background = static_cast<Box *>(panel->addChild(std::make_unique<Box>()));
        background->setHitTestVisible(false);
        title = static_cast<Label *>(panel->addChild(ui::label({.text = "Channel topic"})));
        title->setUseMarkup(false);
        title->setMaxLines(1);
        title->setHitTestVisible(false);
        text = static_cast<Input *>(panel->addChild(std::make_unique<Input>()));
        text->setMultiline(true);
        text->setDisplayProjector([](std::string_view raw) {
            const auto fill = themeForegroundColor("surface_container_high");
            auto document = parseIrcFormatting(
                raw, themePairedForeground(fill, themeForegroundColor("on_surface")), fill);
            std::string normal, contrast;
            for (const auto &run : document.runs) {
                const auto visible =
                    std::string_view(document.text).substr(run.start, run.end - run.start);
                irc_detail::appendMarkup(normal, visible, run.style, true);
                irc_detail::appendMarkup(contrast, visible, run.style, false);
            }
            return Input::DisplayProjection{std::move(document.text), std::move(normal),
                                            std::move(contrast), std::move(document.rawToDisplay)};
        });
        text->setMinLayoutWidth(0);
        text->setPlaceholder("No topic set");
        text->inputArea()->setTabFocusKey("channel-topic-text");
        text->inputArea()->setTooltip("Channel topic · Select and copy · Escape close");
        // Reject every native edit path without disabling selection and copy.
        text->setEditValidator([](auto, auto, bool) { return false; });
        text->setOnKeyEvent([this](std::uint32_t sym, std::uint32_t) {
            if (sym != XKB_KEY_Escape)
                return false;
            cancel();
            return true;
        });
        close = static_cast<ChromeButton *>(panel->addChild(std::make_unique<ChromeButton>(
            "x", [this](Node &, std::optional<InputArea::PointerData>) { cancel(); })));
        close->hint("Close channel topic");
        close->setTabFocusKey("channel-topic-close");
    }
    void cancel() {
        auto callback = std::move(dismiss);
        owner.hide();
        if (callback)
            callback();
    }
    void geometry() {
        const float margin = std::min({8 * scale, owner.width() / 8, owner.height() / 8});
        const float w = std::max(0.f, std::min(520 * scale, owner.width() - 2 * margin));
        const float h = std::max(0.f, std::min(260 * scale, owner.height() - 2 * margin));
        place(*blocker, 0, 0, owner.width(), owner.height());
        place(*panel,
              std::clamp(anchor.x + anchor.width - w, margin,
                         std::max(margin, owner.width() - w - margin)),
              std::clamp(anchor.y + anchor.height + 4 * scale, margin,
                         std::max(margin, owner.height() - h - margin)),
              w, h);
        place(*background, 0, 0, w, h);
        const auto fill = themeForegroundColor("surface_container_high");
        background->setFill(fill);
        background->setBorder(themeForegroundColor("outline_variant"), scale);
        background->setRadius(themeCornerRadius());
        const float pad = std::min(12 * scale, w / 8);
        const float extent = hitExtent(scale);
        labelStyle(*title, 14 * scale,
                   themePairedForeground(fill, themeForegroundColor("on_surface")));
        title->setPosition(pad, pad);
        title->setMaxWidth(std::max(0.f, w - 3 * pad - extent));
        close->sync(scale, fill);
        place(*close, std::max(0.f, w - pad - extent), pad, extent, extent);
        const auto &font = themeMessageFont();
        if (appliedFamily != font.family) {
            appliedFamily = font.family;
            text->setFontFamily(appliedFamily);
        }
        if (appliedFeatures != font.features) {
            appliedFeatures = font.features;
            text->setFontFeatures(appliedFeatures);
        }
        text->setFontWeight(font.weight);
        text->setFontSize(14 * scale);
        text->setHorizontalPadding(8 * scale);
        place(*text, pad, extent + 2 * pad, std::max(0.f, w - 2 * pad),
              std::max(0.f, h - extent - 3 * pad));
    }
};

TopicPopover::TopicPopover() : impl(std::make_unique<Impl>(*this)) {
    setParticipatesInLayout(false);
    setZIndex(1080);
    setVisible(false);
    setHitTestVisible(false);
}
TopicPopover::~TopicPopover() = default;
void TopicPopover::setInputDispatcher(InputDispatcher &dispatcher) {
    impl->dispatcher = &dispatcher;
}
void TopicPopover::show(std::string_view topic, LayoutRect anchor, std::function<void()> dismiss) {
    const bool opening = !active();
    if (opening)
        hide();
    impl->anchor = anchor;
    impl->dismiss = std::move(dismiss);
    impl->text->setValue(topic);
    setVisible(true);
    setHitTestVisible(true);
    impl->geometry();
    if (impl->dispatcher)
        impl->dispatcher->setFocus(impl->text->inputArea());
    if (opening && impl->motionEnabled && MotionService::instance().enabled() &&
        animationManager()) {
        impl->panel->setOpacity(.6f);
        auto *panel = impl->panel;
        animationManager()->animate(
            .6f, 1.f, 150, Easing::EaseOutCubic,
            [panel](float opacity) { panel->setOpacity(opacity); }, {}, panel);
    }
}
void TopicPopover::hide() {
    if (active() && impl->dispatcher)
        impl->dispatcher->cancelPointerCapture();
    if (auto *manager = animationManager())
        manager->cancelForOwner(impl->panel);
    impl->panel->setOpacity(1);
    impl->blocker->dispatchCancel();
    impl->panel->dispatchCancel();
    impl->text->inputArea()->dispatchCancel();
    impl->close->dispatchCancel();
    if (impl->dispatcher && (impl->dispatcher->focusedArea() == impl->text->inputArea() ||
                             impl->dispatcher->focusedArea() == impl->close))
        impl->dispatcher->setFocus(nullptr);
    setVisible(false);
    setHitTestVisible(false);
    impl->dismiss = {};
}
bool TopicPopover::active() const { return visible(); }
void TopicPopover::sync(float width, float height, float scale, bool motionEnabled) {
    setSize(std::max(0.f, width), std::max(0.f, height));
    impl->scale = std::max(.1f, scale);
    impl->motionEnabled = motionEnabled;
    if (!motionEnabled || !MotionService::instance().enabled()) {
        if (auto *manager = animationManager())
            manager->cancelForOwner(impl->panel);
        impl->panel->setOpacity(1);
    }
    if (active())
        impl->geometry();
}
bool TopicPopover::handleKey(const InputArea::KeyData &key) {
    if (!active() || !key.pressed)
        return false;
    if (key.sym == XKB_KEY_Tab || key.sym == XKB_KEY_ISO_Left_Tab) {
        if (impl->dispatcher)
            impl->dispatcher->cycleTabFocusInSubtree(this, key.modifiers & KeyMod::Shift);
        return true;
    }
    if (key.sym != XKB_KEY_Escape)
        return false;
    impl->cancel();
    return true;
}
Input &TopicPopover::topicInput() { return *impl->text; }
void TopicPopover::doLayout(Renderer &renderer) {
    impl->geometry();
    Node::doLayout(renderer);
}

} // namespace blast
