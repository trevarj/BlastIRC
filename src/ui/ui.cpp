#include "ui.hpp"
#include "../application.hpp"
#include "../irc/protocol.hpp"
#include "../key_bindings.hpp"
#include "../model.hpp"
#include "../platform/chat_summary.hpp"
#include "../platform/clipboard.hpp"
#include "../platform/file_picker.hpp"
#include "../preview.hpp"
#include "../render/graphics.hpp"
#include "../theme/theme.hpp"
#include "../upload.hpp"
#include "bmx.hpp"
#include "buffer_chrome.hpp"
#include "chat_games.hpp"
#include "command_completion.hpp"
#include "dialogs.hpp"
#include "doom.hpp"
#include "editor.hpp"
#include "emoji_picker.hpp"
#include "halfpipe.hpp"
#include "irc_format.hpp"
#include "logic.hpp"
#include "media_preview.hpp"
#include "mode_line.hpp"
#include "presentation.hpp"
#include "sidebar.hpp"
#include "summary_pane.hpp"
#include "symbols.hpp"
#include "transcript.hpp"
#include "workspace.hpp"
#include <algorithm>
#include <array>
#include <bitset>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <core/input/key_chord.h>
#include <core/input/key_modifiers.h>
#include <core/input/key_symbols.h>
#include <core/input/keybind_matcher.h>
#include <core/text_clipboard.h>
#include <core/ui_phase.h>
#include <cstdlib>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <future>
#include <iterator>
#include <optional>
#include <render/animation/animation_manager.h>
#include <render/animation/motion_service.h>
#include <render/codecs/codecs.h>
#include <render/core/image_decoder.h>
#include <render/core/image_resize.h>
#include <render/core/texture_manager.h>
#include <render/scene/input_dispatcher.h>
#include <set>
#include <span>
#include <stdexcept>
#include <sys/stat.h>
#include <thread>
#include <ui/builders.h>
#include <ui/controls/button.h>
#include <ui/controls/context_menu.h>
#include <ui/controls/image.h>
#include <ui/controls/input.h>
#include <ui/controls/select_popup_context.h>
#include <unistd.h>
#include <utility>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

namespace blast {
void configureNativeControlBindings() {
    // Native controls have no default matchers; install the SDK host's standard bindings.
    KeybindMatcher::setMatcher(KeybindAction::Validate,
                               [](std::uint32_t sym, std::uint32_t modifiers) {
                                   return modifiers == 0 && KeySymbol::isEnterOrSpace(sym);
                               });
    constexpr std::pair<KeybindAction, KeyChord> nativeBindings[] = {
        {KeybindAction::Cancel, {XKB_KEY_Escape, 0}},
        {KeybindAction::Left, {XKB_KEY_Left, 0}},
        {KeybindAction::Right, {XKB_KEY_Right, 0}},
        {KeybindAction::Up, {XKB_KEY_Up, 0}},
        {KeybindAction::Down, {XKB_KEY_Down, 0}},
        {KeybindAction::TabNext, {XKB_KEY_Tab, 0}},
        {KeybindAction::TabPrevious, {XKB_KEY_ISO_Left_Tab, KeyMod::Shift}},
        {KeybindAction::Delete, {XKB_KEY_Delete, 0}},
        {KeybindAction::Copy, {XKB_KEY_c, KeyMod::Ctrl}},
        {KeybindAction::Save, {XKB_KEY_s, KeyMod::Ctrl}},
    };
    for (const auto &[action, chord] : nativeBindings) {
        KeybindMatcher::setMatcher(action, [chord](std::uint32_t sym, std::uint32_t modifiers) {
            return keyChordMatches(chord, sym, modifiers);
        });
    }
    Input::setValidateKeyMatcher([](std::uint32_t sym, std::uint32_t modifiers) {
        return KeybindMatcher::matches(KeybindAction::Validate, sym, modifiers);
    });
}

int emacsListStep(std::uint32_t sym, std::uint32_t modifiers) {
    if (modifiers != KeyMod::Ctrl)
        return 0;
    const auto key = xkb_keysym_to_lower(sym);
    return key == XKB_KEY_n ? 1 : key == XKB_KEY_p ? -1 : 0;
}

std::string commandLabel(const Model &model, std::string_view label, std::string_view command) {
    std::string result(label);
    if (const auto binding = model.settings.bindings.find(std::string(command));
        binding != model.settings.bindings.end() && !binding->second.empty())
        result.append(" · ").append(binding->second);
    return result;
}
std::string foolDefaultLabel(FoolDisplay display) {
    const auto name = display == FoolDisplay::Hidden  ? "Hidden"
                      : display == FoolDisplay::Shown ? "Shown"
                                                      : foolTreatmentNames[std::size_t(display)];
    return "Use default (" + std::string(name) + ")";
}
namespace {
constexpr float panePaddingX = 12.f;
constexpr float navigationExpandedExtent = 250.f, peopleExpandedExtent = 220.f;
constexpr float compactPanelExtent = 56.f;
constexpr SidebarMode nextSidebarChoice(SidebarMode preferred, SidebarMode regularEffective) {
    const auto current = regularEffective == SidebarMode::Hidden && preferred != SidebarMode::Hidden
                             ? preferred
                             : regularEffective;
    return nextSidebarMode(current);
}
float shellOuterPadding(float width, float height, float scale) {
    const bool compact = height < 600 * scale || width < 1000 * scale;
    return (height < 360 * scale ? 4.f : compact ? 8.f : 12.f) * scale;
}
float conversationPaddingY(float height, float scale) {
    return height < 360 * scale ? 0.f : 8 * scale;
}
float panelWidth(SidebarMode mode, float expanded, float compact) {
    return mode == SidebarMode::Expanded ? expanded : mode == SidebarMode::Compact ? compact : 0.f;
}
constexpr float expandedNavigationChatWidth = 480.f;
float minimumChatWidth(float scale) {
    return std::max(360 * scale,
                    EditorStore::minimumComposerWidth(scale) + 2 * panePaddingX * scale);
}
float fittedRailWidth(const Workspace &workspace, float width, float outer, float scale) {
    float preferred = workspace.serverRailWidth().value_or(76.f) * scale;
    if (workspace.serverRailWidth()) {
        const float minimumChat = minimumChatWidth(scale);
        preferred = std::min(
            preferred,
            std::max(Workspace::minServerRailWidth * scale,
                     width - 4 * outer -
                         workspace.compactChannelSidebarWidth().value_or(compactPanelExtent) *
                             scale -
                         minimumChat));
    }
    return std::min(preferred, std::max(0.f, width - 2 * outer));
}
std::pair<SidebarMode, SidebarMode> fitSidebarModes(SidebarMode navigation, SidebarMode people,
                                                    float remaining, float boundary, float scale,
                                                    float minimumChat, float navigationExtent,
                                                    float navigationCompactExtent) {
    const float compact = compactPanelExtent * scale;
    const auto chatFor = [&](SidebarMode left, SidebarMode right) {
        return remaining -
               (left == SidebarMode::Hidden
                    ? 0.f
                    : panelWidth(left, navigationExtent, navigationCompactExtent) + boundary) -
               (right == SidebarMode::Hidden
                    ? 0.f
                    : panelWidth(right, peopleExpandedExtent * scale, compact) + boundary);
    };
    if (people == SidebarMode::Expanded && chatFor(navigation, people) < minimumChat)
        people = SidebarMode::Compact;
    if (navigation == SidebarMode::Expanded &&
        chatFor(navigation, people) < std::max(minimumChat, expandedNavigationChatWidth * scale))
        navigation = SidebarMode::Compact;
    if (people == SidebarMode::Compact && chatFor(navigation, people) < minimumChat)
        people = SidebarMode::Hidden;
    return {navigation, people};
}
bool withinNode(const Node *node, const Node *root) {
    for (; node; node = node->parent())
        if (node == root)
            return true;
    return false;
}
bool visibleWithinNode(const Node *node, const Node *root) {
    for (; node; node = node->parent()) {
        if (!node->visible())
            return false;
        if (node == root)
            return true;
    }
    return false;
}
Input *nativeInputFor(InputArea *area) {
    if (!area)
        return nullptr;
    if (auto *input = dynamic_cast<Input *>(area->textInputClient()))
        return input;
    for (Node *node = area; node; node = node->parent())
        if (auto *input = dynamic_cast<Input *>(node))
            return input;
    return nullptr;
}
bool pressedWithin(const Node &node) {
    if (const auto *area = dynamic_cast<const InputArea *>(&node); area && area->pressed())
        return true;
    for (const auto &child : node.children())
        if (pressedWithin(*child))
            return true;
    return false;
}
void place(Node &node, float x, float y, float width, float height) {
    node.setPosition(x, y);
    node.setSize(std::max(0.f, width), std::max(0.f, height));
}
void place(Node &node, const WorkspaceRect &rect) {
    place(node, rect.x, rect.y, rect.width, rect.height);
}
bool inside(const WorkspaceRect &r, float x, float y) {
    return x >= r.x && y >= r.y && x < r.x + r.width && y < r.y + r.height;
}
void queue(Model &model, std::string type, std::string buffer = {}, std::string text = {},
           std::string extra = {}) {
    model.actions.push_back(
        {std::move(type), std::move(buffer), std::move(text), std::move(extra)});
}
ContextMenuEntry menuLeaf(std::vector<std::string> &commands, std::string label,
                          std::string_view icon, std::string command) {
    ContextMenuEntry entry{};
    entry.value = commands.size();
    entry.label = std::move(label);
    entry.icon = icon;
    commands.push_back(std::move(command));
    return entry;
}
ContextMenuEntry menuRadio(std::vector<std::string> &commands, std::string label,
                           std::string_view icon, std::string command, bool selected) {
    auto entry = menuLeaf(commands, std::move(label), icon, std::move(command));
    entry.radio = true;
    entry.toggleState = selected ? 1 : 0;
    return entry;
}
constexpr std::string_view summaryCountCommand = "chat-summary-count:";
constexpr std::string_view summaryTopicCommand = "summarize-topic:";
std::vector<ContextMenuEntry> summaryCountChoices(std::vector<std::string> &commands, int current,
                                                  bool showHeading = false) {
    std::vector<ContextMenuEntry> entries;
    entries.reserve(8 + int(showHeading));
    if (showHeading) {
        ContextMenuEntry heading{};
        heading.label = "Messages to summarize · " + std::to_string(current);
        heading.header = true;
        entries.push_back(std::move(heading));
    }
    for (const int count : {10, 25, 50, 100, 500, 1000, ChatSummarySettings::maxMessages})
        entries.push_back(menuRadio(commands, std::to_string(count) + " messages", "",
                                    std::string(summaryCountCommand) + std::to_string(count),
                                    current == count));
    entries.push_back(menuLeaf(commands, "Custom…", "settings",
                               std::string(summaryCountCommand) + "custom"));
    return entries;
}
enum class PaletteKind { Buffer, Setting, Command, History };
enum class PaletteScope { All, Buffers, Channels, Dms, Settings, Commands, History };

std::string_view trimPaletteQuery(std::string_view text) {
    constexpr std::string_view whitespace = " \t\r\n\f\v";
    const auto start = text.find_first_not_of(whitespace);
    return start == text.npos ? std::string_view{}
                              : text.substr(start, text.find_last_not_of(whitespace) - start + 1);
}

PaletteScope paletteScope(std::string_view &text, bool universal) {
    if (!universal)
        return PaletteScope::Buffers;
    for (const auto &[prefix, scope] :
         {std::pair{">", PaletteScope::Commands}, std::pair{"#", PaletteScope::Channels},
          std::pair{"@", PaletteScope::Dms}, std::pair{"settings:", PaletteScope::Settings},
          std::pair{"messages:", PaletteScope::History}}) {
        const auto length = std::string_view(prefix).size();
        if (text.size() >= length && g_ascii_strncasecmp(text.data(), prefix, length) == 0) {
            text = trimPaletteQuery(text.substr(length));
            return scope;
        }
    }
    return PaletteScope::All;
}

std::string_view paletteBufferIcon(const Buffer &buffer) {
    if (buffer.kind == "channel")
        return "hash";
    if (buffer.kind == "query")
        return "user";
    if (buffer.kind == "server")
        return "server";
    if (buffer.id == BookmarksBufferId)
        return "bookmark";
    if (buffer.kind == "summary")
        return "robot";
    if (buffer.kind == "mentions")
        return "at";
    return "search";
}

std::string_view paletteCommandIcon(std::string_view command) {
    if (command.starts_with("message-style:"))
        return "palette";
    if (command == "switch-buffer")
        return "messages";
    if (command == "jump-channel")
        return "scan";
    if (command == "toggle-navigation")
        return "compass";
    if (command == "toggle-networks")
        return "server";
    if (command == "toggle-people" || command.starts_with("presence:"))
        return "users";
    if (command == "search" || command == "global-search")
        return "search";
    if (command == "bookmarks")
        return "bookmark";
    if (command == "activity-filter")
        return "filter";
    if (command == "settings")
        return "settings";
    if (command == "mute-buffer")
        return "bell-off";
    if (command == "unmute-buffer")
        return "bell";
    if (command == "archive-buffer")
        return "archive";
    if (command == "unarchive-buffer")
        return "archive-off";
    if (command == "pin-buffer")
        return "pin";
    if (command == "unpin-buffer")
        return "unpin";
    if (command == "connect" || command == "disconnect" || command == "add-server" ||
        command == "manage-networks")
        return "server";
    if (command == "load-history" || command == "clear-history")
        return "history";
    if (command == "mark-read")
        return "checks";
    if (command == "close-buffer" || command == "quit")
        return "trash";
    if (command == "restart")
        return "refresh";
    if (command == "topic")
        return "info-circle";
    if (command == "message-prev" || command == "message-next")
        return "messages";
    if (command == "message-reply")
        return "message";
    if (command == "message-react")
        return "mood-smile";
    if (command == "insert-text")
        return "typography";
    if (command == "send" || command == "reply")
        return "message";
    if (command == "copy")
        return "copy";
    if (command == "paste")
        return "clipboard";
    if (command == "complete")
        return "sparkles";
    if (command == "cancel")
        return "x";
    if (command == "undo")
        return "arrow-back-up";
    if (command == "redo")
        return "arrow-forward-up";
    return "terminal";
}
} // namespace
std::string sidebarModeToggleLabel(std::string_view panel, SidebarMode preferred,
                                   SidebarMode regularEffective) {
    std::string label(panel);
    label.append(": ").append(sidebarModeToken(regularEffective)).append("; next ");
    label.append(sidebarModeToken(nextSidebarChoice(preferred, regularEffective)));
    if (preferred != regularEffective) {
        label.append(" (preferred ").append(sidebarModeToken(preferred));
        if (regularEffective == SidebarMode::Hidden)
            label.append("; limited space");
        label.push_back(')');
    }
    return label;
}
std::string bindingStroke(const InputArea::KeyData &key) {
    std::string name;
    switch (key.sym) {
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
        name = "ret";
        break;
    case XKB_KEY_Tab:
    case XKB_KEY_ISO_Left_Tab:
        name = "tab";
        break;
    case XKB_KEY_space:
        name = "spc";
        break;
    case XKB_KEY_BackSpace:
        name = "backspace";
        break;
    case XKB_KEY_Escape:
        name = "escape";
        break;
    case XKB_KEY_Left:
        name = "left";
        break;
    case XKB_KEY_Right:
        name = "right";
        break;
    case XKB_KEY_Up:
        name = "up";
        break;
    case XKB_KEY_Down:
        name = "down";
        break;
    case XKB_KEY_Page_Up:
    case XKB_KEY_KP_Page_Up:
        name = "prior";
        break;
    case XKB_KEY_Page_Down:
    case XKB_KEY_KP_Page_Down:
        name = "next";
        break;
    case XKB_KEY_Home:
        name = "home";
        break;
    case XKB_KEY_End:
        name = "end";
        break;
    case XKB_KEY_Delete:
        name = "delete";
        break;
    case XKB_KEY_Shift_L:
    case XKB_KEY_Shift_R:
    case XKB_KEY_Control_L:
    case XKB_KEY_Control_R:
    case XKB_KEY_Alt_L:
    case XKB_KEY_Alt_R:
    case XKB_KEY_Super_L:
    case XKB_KEY_Super_R:
        return {};
    default: {
        char text[64]{};
        if (xkb_keysym_to_utf8(key.sym, text, sizeof(text)) > 1)
            name = text;
        else if (xkb_keysym_get_name(xkb_keysym_to_lower(key.sym), text, sizeof(text)) > 0)
            name = text;
        break;
    }
    }
    if (name.empty())
        return {};
    bool shift = key.modifiers & KeyMod::Shift;
    // These are the actual shifted symbols in the Emacs keymap, not S-, / S-.
    if (key.sym == XKB_KEY_less || key.sym == XKB_KEY_greater) {
        name = key.sym == XKB_KEY_less ? "<" : ">";
        shift = false;
    }
    std::string result;
    if (key.modifiers & KeyMod::Ctrl)
        result += "c-";
    if (key.modifiers & KeyMod::Alt)
        result += "m-";
    if (key.modifiers & KeyMod::Super)
        result += "super-";
    if (shift)
        result += "s-";
    result += name;
    return ui_logic::canonical(result);
}
namespace {
bool workspaceCommand(std::string_view name) {
    if (name == "insert-text" || (name.starts_with('/') && !localGameCommand(name.substr(1)).empty()))
        return true;
    const auto command = bindingCommands().find(name);
    return command != bindingCommands().end() &&
           (command->second.group == BindingGroup::Irc ||
            ((command->second.group == BindingGroup::Navigation ||
              command->second.group == BindingGroup::Other) &&
             name != "scroll-up" && name != "scroll-down" && name != "beginning-of-buffer" &&
             name != "end-of-buffer"));
}
// Local review only: never pass untrusted files to the SVG-capable file loader.
class UploadPreview final : public Box {
  public:
    void reset(std::string path = {}, std::optional<UploadFileIdentity> identity = {}) {
        if (image_)
            removeChild(image_);
        image_ = nullptr;
        path_ = std::move(path);
        identity_ = identity;
        pending_ = !path_.empty();
        setVisible(pending_);
        markLayoutDirty();
    }

    void showForReview(bool show) { setVisible(show && (pending_ || image_)); }
    bool previewUnavailable() const { return !path_.empty() && !pending_ && !image_; }

    void prepare(Renderer &renderer, float width, float heightCap, float scale) {
        if (pending_) {
            pending_ = false;
            load(renderer);
            setVisible(image_ != nullptr);
        }
        if (!image_)
            return;
        const float inset = 6 * scale;
        const float height = std::min(heightCap, width * aspectHeight_ + 2 * inset);
        setSize(width, height);
        setFill(themeForegroundColor("surface"));
        setBorder(themeForegroundColor("outline_variant"), 1);
        setRadius(themeCornerRadius());
        place(*image_, inset, inset, std::max(0.f, width - 2 * inset),
              std::max(0.f, height - 2 * inset));
    }

  private:
    void load(Renderer &renderer) {
        if (!identity_ || !identity_->size || identity_->size > 32ULL * 1024 * 1024)
            return;
        struct File {
            int fd;
            ~File() {
                if (fd >= 0)
                    ::close(fd);
            }
        } file{::open(path_.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW)};
        const auto current = [&]() {
            struct stat s{};
            if (file.fd < 0 || ::fstat(file.fd, &s) != 0 || !S_ISREG(s.st_mode) || s.st_size < 0)
                return false;
            const UploadFileIdentity actual{static_cast<std::uint64_t>(s.st_dev),
                                            static_cast<std::uint64_t>(s.st_ino),
                                            static_cast<std::uint64_t>(s.st_size),
                                            s.st_mtim.tv_sec,
                                            s.st_mtim.tv_nsec,
                                            s.st_ctim.tv_sec,
                                            s.st_ctim.tv_nsec};
            return actual == *identity_ && inspectUploadFile(path_) == identity_;
        };
        if (!current())
            return;
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(identity_->size));
        std::size_t done = 0;
        while (done < bytes.size()) {
            const auto count = ::read(file.fd, bytes.data() + done, bytes.size() - done);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                return;
            done += static_cast<std::size_t>(count);
        }
        auto raster = PreviewService::raster(bytes);
        std::vector<std::uint8_t> pixels;
        int w = 0, h = 0;
        const bool gif =
            bytes.size() >= 10 && (std::equal(bytes.begin(), bytes.begin() + 6, "GIF87a") ||
                                   std::equal(bytes.begin(), bytes.begin() + 6, "GIF89a"));
        if (gif) {
            w = bytes[6] | (bytes[7] << 8);
            h = bytes[8] | (bytes[9] << 8);
        } else if (raster) {
            w = raster->width;
            h = raster->height;
        }
        if (w <= 0 || h <= 0 || w > 8192 || h > 8192 ||
            static_cast<std::uint64_t>(w) * h > 16ULL * 1024 * 1024)
            return;
        if (gif) {
            auto decoded =
                codecs::decodeAnimatedGif(bytes.data(), bytes.size(), 1, 64ULL * 1024 * 1024);
            if (!decoded || decoded->width != w || decoded->height != h || decoded->frames.empty())
                return;
            pixels = std::move(decoded->frames.front().rgba);
        } else {
            auto decoded = decodeRasterImage(bytes.data(), bytes.size());
            if (!decoded ||
                !((decoded->width == w && decoded->height == h) ||
                  (raster->extension == ".jpg" && decoded->width == h && decoded->height == w)))
                return;
            w = decoded->width;
            h = decoded->height;
            pixels = std::move(decoded->pixels);
        }
        if (!current())
            return;
        // ponytail: one static first frame, bounded to 480px; no animation or large-file copy.
        if (std::max(w, h) > 480) {
            const double factor = 480.0 / std::max(w, h);
            const int resizedW = std::max(1, static_cast<int>(w * factor));
            const int resizedH = std::max(1, static_cast<int>(h * factor));
            pixels =
                resizeToRgba(pixels.data(), w, h, ResizeSourceLayout::Rgba, resizedW, resizedH);
            w = resizedW;
            h = resizedH;
        }
        if (pixels.empty() || !current())
            return;
        auto image = std::make_unique<Image>();
        image->setFit(ImageFit::Contain);
        image->setHitTestVisible(false);
        if (image->setSourceRaw(renderer, pixels.data(), pixels.size(), w, h, 0,
                                PixmapFormat::RGBA)) {
            aspectHeight_ = static_cast<float>(h) / w;
            image_ = static_cast<Image *>(addChild(std::move(image)));
        }
    }
    Image *image_ = nullptr;
    std::string path_;
    std::optional<UploadFileIdentity> identity_;
    bool pending_ = false;
    float aspectHeight_ = 1;
};

class UploadSheet final : public Box {
  public:
    ScrollView *scroll = nullptr;
    Input *editor = nullptr;
    UploadPreview *preview = nullptr;

    void fit(WorkspaceRect bounds, float scale) {
        if (bounds.x == bounds_.x && bounds.y == bounds_.y && bounds.width == bounds_.width &&
            bounds.height == bounds_.height && scale == scale_)
            return;
        bounds_ = bounds;
        scale_ = scale;
        markLayoutDirty();
    }

  protected:
    void doLayout(Renderer &renderer) override {
        const float margin = std::min(12 * scale_, std::min(bounds_.width, bounds_.height) * .05f);
        const float width = std::max(1.f, std::min(480 * scale_, bounds_.width - 2 * margin));
        const float bottom =
            bounds_.y + bounds_.height - margin - std::min(54 * scale_, bounds_.height * .15f);
        const float available = std::max(1.f, bottom - bounds_.y - margin);
        const float contentWidth = std::max(1.f, width - scroll->scrollbarGutter());
        const float inner = std::max(1.f, contentWidth - 28 * scale_);
        if (editor->visible())
            editor->setSize(inner, std::clamp(available * .38f, 104 * scale_, 164 * scale_));
        if (preview->visible())
            preview->prepare(renderer, inner, std::min(212 * scale_, available * .42f), scale_);
        LayoutConstraints constraints;
        constraints.setExactWidth(contentWidth);
        const float height =
            std::clamp(scroll->content()->measure(renderer, constraints).height, 1.f, available);
        place(*this, bounds_.x + (bounds_.width - width) / 2, bottom - height, width, height);
        place(*scroll, 0, 0, width, height);
        Box::doLayout(renderer);
    }

  private:
    WorkspaceRect bounds_;
    float scale_ = 1;
};
class AppLogo final : public Node {
  public:
    AppLogo() {
        image_ = static_cast<Image *>(addChild(std::make_unique<Image>()));
        image_->setFit(ImageFit::Contain);
        image_->setHitTestVisible(false);
        setHitTestVisible(false);
    }

  protected:
    void doLayout(Renderer &renderer) override {
        if (path_.empty()) {
            std::array<std::filesystem::path, 3> roots;
#ifdef BLASTIRC_ASSET_DIR
            roots[0] = BLASTIRC_ASSET_DIR;
#endif
            roots[1] = "assets";
            std::error_code error;
            const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
            if (!error)
                roots[2] = executable.parent_path() / "../share/blastirc/assets";
            for (const auto &root : roots) {
                if (root.empty())
                    continue;
                const auto path = root / "icon.png";
                if (std::filesystem::is_regular_file(path, error)) {
                    path_ = path.string();
                    break;
                }
            }
            if (path_.empty())
                throw std::runtime_error("missing BlastIRC app icon");
        }
        // Decode once; rail resizing only scales the cached GPU image.
        if (!image_->hasImage() && !image_->setSourceFile(renderer, path_))
            throw std::runtime_error("cannot decode BlastIRC app icon: " + path_);
        place(*image_, 0, 0, width(), height());
        Node::doLayout(renderer);
    }

  private:
    Image *image_ = nullptr;
    std::string path_;
};

class IconButton final : public InputArea {
  public:
    IconButton(std::string_view icon, std::string tooltip, std::function<void()> click)
        : click_(std::move(click)) {
        setFocusable(true);
        hint(tooltip);
        background_ = static_cast<Box *>(addChild(std::make_unique<Box>()));
        background_->setHitTestVisible(false);
        icon_ = static_cast<LucideIcon *>(addChild(std::make_unique<LucideIcon>(icon, 18)));
        icon_->setHitTestVisible(false);
        setOnClick([this](const PointerData &) { click_(); });
        setOnKeyDown([this](const KeyData &key) {
            if (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_KP_Enter ||
                key.sym == XKB_KEY_space)
                click_();
        });
    }
    void selected(bool value) { selected_ = value; }
    void hint(std::string_view value) {
        if (tooltip_ != value) {
            tooltip_ = value;
            setTooltip(tooltip_);
        }
    }
    void sync(float scale, bool motionEnabled) {
        scale_ = scale;
        const bool primary = selected_ || pressed();
        const bool hover = hovered() && !primary;
        const auto background = primary ? themeSurfaceColor("primary_container")
                                : hover ? themeSurfaceColor("hover")
                                        : Color{0, 0, 0, 0};
        const auto foreground = themeForegroundColor(primary ? "on_primary_container"
                                                     : hover ? "on_hover"
                                                             : "on_surface");
        const int interaction = pressed() ? 2 : hovered() ? 1 : 0;
        auto *manager = animationManager();
        const bool targetChanged =
            background != targetBackground_ || foreground != targetForeground_;
        if (targetChanged || !motionEnabled || !manager) {
            if (manager && animation_)
                manager->cancel(animation_);
            animation_ = 0;
            const auto fromBackground = displayedBackground_, fromForeground = displayedForeground_;
            targetBackground_ = background;
            targetForeground_ = foreground;
            if (manager && motionEnabled && interaction_ >= 0 && interaction != interaction_) {
                animation_ = manager->animate(
                    0.f, 1.f, 100.f, Easing::EaseOutCubic,
                    [this, fromBackground, fromForeground](float progress) {
                        applyColors(lerpColor(fromBackground, targetBackground_, progress),
                                    lerpColor(fromForeground, targetForeground_, progress));
                    },
                    [this] { animation_ = 0; }, this);
            } else
                applyColors(background, foreground);
        }
        interaction_ = interaction;
        if (focused())
            background_->setBorder(themeForegroundColor("secondary"), std::max(1.f, scale));
        else
            background_->clearBorder();
        background_->setRadius(themeCornerRadius());
        // Theme interpolation updates colors directly instead of chasing another tween.
    }

  protected:
    void doLayout(Renderer &renderer) override {
        place(*background_, 0, 0, width(), height());
        const float extent = std::min({18 * scale_, width(), height()});
        place(*icon_, (width() - extent) / 2, (height() - extent) / 2, extent, extent);
        InputArea::doLayout(renderer);
    }

  private:
    void applyColors(Color background, Color foreground) {
        displayedBackground_ = background;
        displayedForeground_ = foreground;
        background_->setFill(background);
        icon_->setColor(foreground);
    }
    AnimationManager::Id animation_ = 0;
    Color displayedBackground_{}, displayedForeground_{}, targetBackground_{}, targetForeground_{};
    int interaction_ = -1;
    Box *background_;
    LucideIcon *icon_;
    std::function<void()> click_;
    std::string tooltip_;
    float scale_ = 1;
    bool selected_ = false;
};
class JumpOverlay final : public InputArea {
  public:
    explicit JumpOverlay(Sidebar &sidebar) : sidebar_(sidebar) {
        setFocusable(true);
        setTabFocusKey("channel-jump");
        setAcceptedButtons(buttonMask({BTN_LEFT, BTN_RIGHT, BTN_MIDDLE}));
        setTooltip("Type hint keys; Page Up/Down or wheel scrolls; Escape cancels");
        setClipChildren(true);
        scrim_ = static_cast<Box *>(addChild(std::make_unique<Box>()));
        scrim_->setHitTestVisible(false);
    }
    void begin(std::vector<ui_logic::JumpHint> hints) {
        hints_ = std::move(hints);
        badges_.reserve(hints_.size());
        while (badges_.size() < hints_.size()) {
            auto box = std::make_unique<Box>();
            box->setHitTestVisible(false);
            auto label = std::make_unique<Label>();
            label->setUseMarkup(false);
            label->setMaxLines(1);
            label->setHitTestVisible(false);
            auto *text = static_cast<Label *>(box->addChild(std::move(label)));
            auto *background = static_cast<Box *>(addChild(std::move(box)));
            badges_.push_back({background, text});
        }
        for (std::size_t i = hints_.size(); i < badges_.size(); ++i)
            badges_[i].box->setVisible(false);
        prefix_.clear();
        markLayoutDirty();
    }
    std::span<const ui_logic::JumpHint> hints() const { return hints_; }
    void prefix(std::string_view value) {
        prefix_.assign(value);
        markLayoutDirty();
    }
    void remap(std::string_view oldId, std::string_view newId) {
        if (oldId == newId)
            return;
        auto old = std::find_if(hints_.begin(), hints_.end(),
                                [&](const auto &hint) { return hint.buffer == oldId; });
        if (old == hints_.end())
            return;
        const auto existing = std::find_if(hints_.begin(), hints_.end(),
                                           [&](const auto &hint) { return hint.buffer == newId; });
        const auto oldIndex = static_cast<std::size_t>(old - hints_.begin());
        if (existing != hints_.end()) {
            if (old->keys.starts_with(prefix_) && !existing->keys.starts_with(prefix_)) {
                old->buffer.assign(newId);
                erase(static_cast<std::size_t>(existing - hints_.begin()));
            } else
                erase(oldIndex);
        } else
            old->buffer.assign(newId);
        markLayoutDirty();
    }
    bool prune(const Model &model, std::string_view server) {
        bool changed = false;
        for (std::size_t i = 0; i < hints_.size();) {
            const auto found = model.buffers.find(hints_[i].buffer);
            if (found == model.buffers.end() || found->second.server != server ||
                (found->second.kind != "channel" && found->second.kind != "query")) {
                erase(i);
                changed = true;
            } else
                ++i;
        }
        if (changed)
            markLayoutDirty();
        return changed;
    }

  protected:
    void doLayout(Renderer &renderer) override {
        const float scale = themeScale();
        place(*scrim_, 0, 0, width(), height());
        scrim_->setFill(withAlpha(themeColor("scrim"), .68f));
        const auto anchors = sidebar_.hintRects();
        for (std::size_t i = 0; i < hints_.size(); ++i) {
            const auto &hint = hints_[i];
            auto &badge = badges_[i];
            const auto anchor = std::find_if(anchors.begin(), anchors.end(), [&](const auto &rect) {
                return rect.buffer == hint.buffer;
            });
            const bool visible = hint.keys.starts_with(prefix_) && anchor != anchors.end();
            badge.box->setVisible(visible);
            if (!visible)
                continue;
            badge.label->setText(std::string_view(hint.keys).substr(prefix_.size()));
            badge.label->setFontFamily(themeUiFont().family);
            badge.label->setFontFeatures(themeUiFont().features);
            badge.label->setFontSize(14 * scale);
            badge.label->setFontWeight(FontWeight::Bold);
            badge.label->setColor(themeForegroundColor("on_primary_container"));
            badge.label->measure(renderer);
            const float badgeWidth = badge.label->width() + 12 * scale;
            const float badgeHeight = badge.label->height() + 8 * scale;
            const float x =
                std::clamp(anchor->x + 6 * scale, 0.f, std::max(0.f, width() - badgeWidth));
            const float y = std::clamp(anchor->y + (anchor->height - badgeHeight) / 2, 0.f,
                                       std::max(0.f, height() - badgeHeight));
            place(*badge.box, x, y, badgeWidth, badgeHeight);
            place(*badge.label, 6 * scale, 4 * scale, badge.label->width(), badge.label->height());
            badge.box->setFill(themeForegroundColor("primary_container"));
            badge.box->setBorder(themeForegroundColor("secondary"), 1.f);
            badge.box->setRadius(themeCornerRadius());
        }
        InputArea::doLayout(renderer);
    }

  private:
    struct Badge {
        Box *box;
        Label *label;
    };
    void erase(std::size_t index) {
        hints_.erase(hints_.begin() + index);
        badges_[hints_.size()].box->setVisible(false);
    }
    Sidebar &sidebar_;
    Box *scrim_;
    std::vector<ui_logic::JumpHint> hints_;
    std::vector<Badge> badges_;
    std::string prefix_;
};
class UiRoot final : public Node {
  public:
    std::function<bool()> afterChildrenLayout;
    std::function<void(Renderer &)> beforeChildrenLayout;
    bool inLayout = false;

  protected:
    void doLayout(Renderer &renderer) override {
        if (inLayout)
            return;
        inLayout = true;
        struct ResetLayout {
            bool &value;
            ~ResetLayout() { value = false; }
        } reset{inLayout};
        if (beforeChildrenLayout)
            beforeChildrenLayout(renderer);
        Node::doLayout(renderer);
        if (afterChildrenLayout && afterChildrenLayout())
            Node::doLayout(renderer);
    }
};
} // namespace

struct Ui::Impl {
    struct PaneView;
    Model &model;
    TextClipboard &clipboard;
    Workspace workspace;
    EditorStore editors;
    // Editors outlive all composer nodes registered with them.
    std::unique_ptr<UiRoot> scene = std::make_unique<UiRoot>();
    std::unique_ptr<MediaPreviewController> media;
    std::vector<FoolRule> mediaFoolRules;
    std::optional<FoolDisplay> mediaFoolDisplay;
    std::map<std::string, bool> mediaBufferFools;
    std::uint64_t sourceJumpRevision = 0;
    std::string mediaBuffer;
    MaterialNode *backdrop = nullptr;
    Box *peopleSurface = nullptr, *topbarDivider = nullptr, *footerDivider = nullptr;
    AppLogo *logo = nullptr;
    InputArea *titleMove = nullptr;
    InputArea *applicationMenu = nullptr;
    IconButton *networksButton = nullptr, *mentionsButton = nullptr, *readAllButton = nullptr;
    bool foldReadAll = false;
    Label *title = nullptr;
    Flex *titleRow = nullptr;
    ModeLine *modeLine = nullptr;
    Sidebar *sidebar = nullptr;
    People *people = nullptr;
    Dialogs *dialogs = nullptr;
    struct ChatSummaryJob {
        std::uint64_t id, resetRevision;
        std::string buffer, conversation, topic;
        std::optional<ChatSummarySettings> history;
        std::optional<std::size_t> count;
        std::unique_ptr<ChatSummaryRequest> agent;
        bool cancelled = false;
    };
    std::optional<ChatSummaryJob> chatSummary;
    std::string summaryReadySource;
    std::uint64_t summaryResetSeen = 0;
    std::map<std::uint64_t, PaneView *> views;
    FurnaceSessions furnace;
    PaneView *activePaneView() const;
    FurnaceSurface *activeFurnace() const;
    void pauseFurnace();
    std::array<InputArea *, 8> resizeEdges{};
    std::array<IconButton *, 4> windowButtons{};
    std::array<std::string, 5> windowBindings;
    std::optional<SidebarMode> navigationHintPreferred, navigationHintEffective;
    ServerRail *rail = nullptr;
    std::array<Box *, 2> navigationDividers{};
    std::array<InputArea *, 2> widthHandles{};
    std::optional<std::size_t> widthDrag;
    float widthDragX = 0, widthDragStart = 0;
    std::optional<float> widthDragSceneX;
    bool widthDragChanged = false;
    SidebarMode widthDragMode = SidebarMode::Expanded;
    bool animatePanelToggle = false;
    JumpOverlay *jump = nullptr;
    emoji::Picker *picker = nullptr;
    symbols::Catalog symbolCatalog;
    struct TextInsertion {
        std::uint64_t pane;
        std::string buffer;
        std::function<bool(std::string_view)> insert;
    };
    std::optional<TextInsertion> textInsertion;
    TopicPopover *topicPopover = nullptr;
    std::optional<std::pair<std::uint64_t, std::string>> topicSource;
    InputDispatcher::TabFocusSnapshot topicFocus;
    std::optional<TranscriptMessageTarget> reactionTarget, paletteMessageTarget;
    std::uint32_t pickerActivationKey = 0;
    std::vector<std::string_view> jumpCandidates;
    std::string jumpPrefix, jumpServer, jumpCancelBinding, jumpCancelChord;
    WorkspaceRect conversationRect;
    int savedUnread = -1;
    Node *palette = nullptr;
    Box *palettePanel = nullptr;
    Input *paletteQuery = nullptr;
    ScrollView *paletteList = nullptr;
    Label *paletteHelp = nullptr, *paletteTitle = nullptr;
    std::string paletteFont, paletteFeatures;
    FontWeight paletteWeight = FontWeight::Normal;
    float paletteScale = 0;
    struct PaletteMatch {
        PaletteKind kind;
        std::string id, label;
        std::string_view icon;
    };
    std::vector<PaletteMatch> matches;
    struct PaletteSource {
        std::string id, target, title, caption, kind;
        bool archived;
    };
    std::vector<PaletteSource> paletteSources;
    std::vector<Button *> paletteRows;
    std::size_t paletteStart = 0;
    std::deque<std::string> pending;
    InputDispatcher *dispatcher = nullptr;
    WindowActions window;
    InputDispatcher::TabFocusSnapshot paletteFocus, jumpFocus;
    float width = 1000, height = 700, scale = 1;
    std::uint64_t conversationFocus = 0;
    bool windowActive = false, paletteOpen = false, universalPalette = false;
    bool paletteTracksBuffers = false;
    SidebarMode navigationRegularMode = SidebarMode::Expanded;
    SidebarMode peopleRegularMode = SidebarMode::Hidden;
    SidebarMode navigationMode = SidebarMode::Expanded, peopleMode = SidebarMode::Hidden;
    bool paletteHadFocus = false, paletteWasComposerInput = false;
    bool jumpOpen = false, jumpRestorePending = false, jumpHadFocus = false;
    bool jumpRestoreAfterLayout = false, restoringJumpFocus = false;
    bool jumpWasComposerInput = false, jumpRevealQueued = false, inputSynchronizing = false;
    bool inputGeometryPending = true;
    bool pointerOwnsTranscriptViewport = false;
    bool jumpTouchActive = false, jumpTouchDragged = false;
    float jumpTouchX = 0, jumpTouchY = 0, jumpTouchLastY = 0;
    std::uint32_t jumpActivationKey = 0;
    enum class TouchPanel { None, Navigation, People, Other, Captured };
    TouchPanel touchPanel = TouchPanel::None;
    bool shellDirty = true;
    std::string lastBuffer, chord, query, publishedActive, selectedServer;
    std::uint64_t draftResetRevision = 0, preferencesResetRevision = 0, cacheResetRevision = 0;
    std::map<std::string, std::string> configuredBindings, activeBindings;
    const auto &keyBindings() {
        if (configuredBindings != model.settings.bindings) {
            configuredBindings = model.settings.bindings;
            activeBindings = ui_logic::unambiguousBindings(configuredBindings);
            chord.clear();
            repeatCommands.clear();
        }
        return activeBindings;
    }
    std::map<std::string, std::string> lastServerBuffer;
    std::size_t selected = 0;
    std::set<std::uint32_t> consumed;
    std::bitset<KEY_MAX + 1> consumedPhysical;
    std::array<std::bitset<KEY_MAX + 1>, 2> pressedPointer, suppressedPointer;
    std::map<std::uint32_t, std::string> repeatCommands;
    std::uint32_t titleClickTime = 0;
    platform::FilePicker filePicker;
    uint64_t dccOpenRequest = 0;
    // Declared before the uploader so its worker stops before private source cleanup.
    StagedUpload privateUpload;
    Clipboard *payloadClipboard = dynamic_cast<Clipboard *>(&clipboard);
    std::uint64_t uploadPayloadRequest = 0;
    enum class UploadSource { File, Text, Clipboard, Image };
    UploadSource uploadSourceKind = UploadSource::File;
    std::string uploadBytes, uploadMime;
    std::shared_ptr<int> uploadAlive = std::make_shared<int>(0);
    Input *uploadText = nullptr;
    UploadPreview *uploadPreview = nullptr;
    bool uploadFocusRequested = false;
    bool uploadDraftChanged = false;
    std::future<UploadRequest> uploadCredentialResult;
    std::jthread uploadCredentialWorker;
    Uploader uploader;
    enum class UploadStage {
        Closed,
        Choosing,
        Reading,
        Preparing,
        Editing,
        Review,
        Uploading,
        Error,
        Complete
    };
    UploadStage uploadStage = UploadStage::Closed;
    EditorStore::UploadOrigin uploadOrigin;
    UploadConfig uploadConfig;
    std::optional<SojuFileHostContext> uploadSoju;
    platform::PickedFile uploadFile;
    std::string uploadSource, uploadSourceTarget, uploadMessage, uploadUrl, uploadHostAuthority;
    std::optional<UploadFileIdentity> uploadFileIdentity;
    UploadProgress uploadProgress;
    bool uploadCancelRequested = false;
    bool uploadAuthorizationRevoked = false;
    UploadSheet *uploadPanel = nullptr;
    Flex *uploadContent = nullptr, *uploadSummary = nullptr, *uploadHost = nullptr,
         *uploadHostActions = nullptr, *uploadActions = nullptr;
    Label *uploadTitle = nullptr, *uploadContext = nullptr, *uploadItem = nullptr,
          *uploadDetail = nullptr, *uploadHostTitle = nullptr, *uploadHostAddress = nullptr,
          *uploadVisibility = nullptr, *uploadCredentials = nullptr, *uploadNotice = nullptr,
          *uploadResult = nullptr;
    std::array<Button *, 8> uploadButtons{};
    std::uint64_t uploadMenuGeneration = 0;
    Node *uploadMenuAnchor = nullptr;
    bool uploadMenuDismissed = false;
    std::uint64_t uploadMenuPane = 0;

    explicit Impl(Model &m, TextClipboard &c)
        : model(m), clipboard(c), workspace(m),
          editors(
              m, c, [this](std::string command) { pending.push_back(std::move(command)); },
              [this](std::uint64_t id) { focus(id); },
              [this](Node &affected) { retireSubtreePointerCapture(affected); }) {
        media = std::make_unique<MediaPreviewController>(model, *scene);
        media->setChanged([this] { mediaChanged(); });
        editors.setReplyReadable([this](std::uint64_t pane, const std::string &message) {
            return replyReadable(pane, message);
        });
        std::erase_if(model.settings.bindings, [](const auto &entry) {
            return entry.first == "close-tab" || entry.first == "next-tab" ||
                   entry.first.starts_with("select-tab:") ||
                   entry.first.starts_with("select-tab-keyboard:") ||
                   entry.first.starts_with("close-tab:") || entry.first.starts_with("reorder-tab:");
        });
        ui_logic::migrateMessageBindings(model.settings.bindings, [this](std::string_view name) {
            return model.settings.bindings.contains(std::string(name));
        });
        ui_logic::migrateActivityBinding(model.settings.bindings, [this](std::string_view name) {
            return model.settings.bindings.contains(std::string(name));
        });
        ui_logic::fillDefaultBindings(model.settings.bindings);
        scene->beforeChildrenLayout = [this](Renderer &renderer) {
            const float naturalWidth =
                renderer
                    .measureText(title->text(), title->fontSize(), title->font(), 0, 1,
                                 title->textAlign(), title->ellipsize(), false)
                    .width;
            const float right = networksButton->x() - 8 * scale;
            const float available = std::max(1.f, right - titleRow->x());
            const float dragReserve = std::min(64 * scale, available * .20f);
            const float titleWidth = std::min(naturalWidth, available - dragReserve);
            title->setMaxWidth(titleWidth);
            titleRow->setSize(titleWidth, titleRow->height());
            applicationMenu->setSize(titleRow->x() + titleWidth - applicationMenu->x(),
                                     applicationMenu->height());
            titleMove->setPosition(titleRow->x() + titleWidth, 0);
            titleMove->setSize(std::max(0.f, right - titleMove->x()), titleMove->height());
        };
        scene->afterChildrenLayout = [this] {
            inputGeometryPending = false;
            const bool restored = restoreJumpFocus(true);
            return focusUploadEditor() || restored;
        };
        editors.setOverlayHost(scene.get());
        editors.setOnEditingStateChanged([this](std::uint64_t paneId) { composerEdited(paneId); });
        editors.setOnUploadRequested([this](std::uint64_t pane, const std::string &buffer,
                                            Node &anchor,
                                            std::optional<InputArea::PointerData> pointer) {
            if (uploadStage != UploadStage::Closed) {
                model.status = "Finish or close the current upload first";
                return;
            }
            uploadSourceKind = UploadSource::File;
            uploadBytes.clear();
            uploadMime.clear();
            showUploadMenu(pane, buffer, anchor, std::move(pointer));
        });
        editors.setOnImageUploadRequested([this](std::uint64_t pane, const std::string &buffer,
                                                 Node &anchor, std::string mime,
                                                 std::string bytes) {
            if (uploadStage != UploadStage::Closed)
                return;
            uploadSourceKind = UploadSource::Image;
            uploadMime = std::move(mime);
            uploadBytes = std::move(bytes);
            showUploadMenu(pane, buffer, anchor, {});
        });
        auto callback = [this](std::string command) { pending.push_back(std::move(command)); };
        backdrop = static_cast<MaterialNode *>(
            scene->addChild(std::make_unique<MaterialNode>(MaterialKind::Backdrop)));
        backdrop->setHitTestVisible(false);
        topbarDivider = static_cast<Box *>(scene->addChild(std::make_unique<Box>()));
        topbarDivider->setHitTestVisible(false);
        footerDivider = static_cast<Box *>(scene->addChild(std::make_unique<Box>()));
        footerDivider->setHitTestVisible(false);
        titleMove = static_cast<InputArea *>(scene->addChild(std::make_unique<InputArea>()));
        titleMove->setOnPress([this](const InputArea::PointerData &event) {
            if (!event.pressed || event.button != BTN_LEFT)
                return;
            if (titleClickTime && event.time - titleClickTime < 300) {
                titleClickTime = 0;
                if (window.toggleMaximize)
                    window.toggleMaximize();
            } else {
                titleClickTime = event.time;
                if (window.beginMove)
                    window.beginMove(event.serial);
            }
        });
        logo = static_cast<AppLogo *>(scene->addChild(std::make_unique<AppLogo>()));
        titleRow = static_cast<Flex *>(scene->addChild(ui::row(
            {.align = FlexAlign::Center},
            ui::label({.out = &title, .text = "BlastIRC", .fontWeight = FontWeight::Bold}))));
        titleRow->setHitTestVisible(false);
        titleRow->setClipChildren(true);
        title->setHitTestVisible(false);
        title->setMaxLines(1);
        modeLine = static_cast<ModeLine *>(
            scene->addChild(std::make_unique<ModeLine>(model, callback, [this](Node &row) {
                retireSubtreePointerCapture(row);
                if (dispatcher && withinNode(dispatcher->focusedArea(), &row))
                    dispatcher->setFocus(nullptr);
            })));
        const std::array<std::pair<const char *, const char *>, 4> tools = {
            {{"panel-left", "Toggle Channels"},
             {"search", "Find Anything"},
             {"settings", "Settings"},
             {"x", "Close window"}}};
        constexpr std::array controlKeys = {"topbar-navigation", "topbar-command",
                                            "topbar-settings", "topbar-close"};
        for (std::size_t i = 0; i < tools.size(); ++i) {
            auto button = std::make_unique<IconButton>(tools[i].first, tools[i].second, [this, i] {
                if (i == 0)
                    pending.emplace_back("toggle-navigation");
                else if (i == 1)
                    pending.emplace_back("execute-command");
                else if (i == 2)
                    pending.emplace_back("settings");
                else {
                    if (window.close)
                        window.close();
                    else
                        queue(model, "quit");
                }
            });
            button->setTabFocusKey(controlKeys[i]);
            if (i == 0)
                button->setFocusOnPointerPress(false);
            windowButtons[i] = static_cast<IconButton *>(scene->addChild(std::move(button)));
        }
        applicationMenu = static_cast<InputArea *>(scene->addChild(std::make_unique<InputArea>()));
        applicationMenu->setTabFocusKey("topbar-application");
        applicationMenu->setTooltip("BlastIRC application menu");
        const auto openApplicationMenu = [this] {
            std::vector<std::string> commands;
            std::vector<ContextMenuEntry> entries;
            entries.push_back(menuLeaf(commands, "Add network", "plus", "add-server"));
            if (foldReadAll && hasUnreadChat())
                entries.push_back(
                    menuLeaf(commands, "Mark all read", "check-check", "mark-all-read"));
            menu(*applicationMenu, std::move(entries), std::move(commands), {});
        };
        applicationMenu->setFocusable(true);
        applicationMenu->setOnClick(
            [openApplicationMenu](const InputArea::PointerData &) { openApplicationMenu(); });
        applicationMenu->setOnKeyDown([openApplicationMenu](const InputArea::KeyData &key) {
            if (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_KP_Enter ||
                key.sym == XKB_KEY_space)
                openApplicationMenu();
        });
        const auto topbarButton = [this](const char *icon, const char *hint, const char *key,
                                         const char *command) {
            auto button = std::make_unique<IconButton>(
                icon, hint, [this, command] { pending.emplace_back(command); });
            button->setTabFocusKey(key);
            button->setFocusOnPointerPress(false);
            return static_cast<IconButton *>(scene->addChild(std::move(button)));
        };
        networksButton =
            topbarButton("server", "Toggle Networks", "topbar-networks", "toggle-networks");
        mentionsButton = topbarButton("at-sign", "Mentions — all networks", "topbar-mentions",
                                      "global-mentions");
        readAllButton = topbarButton("check-check", "Mark all read — all buffers on every network",
                                     "topbar-mark-all-read", "mark-all-read");
        peopleSurface = static_cast<Box *>(scene->addChild(std::make_unique<Box>()));
        peopleSurface->setHitTestVisible(false);
        rail = static_cast<ServerRail *>(scene->addChild(std::make_unique<ServerRail>(
            model, callback, [this](Node &row, InputArea *replacement) {
                retireSubtreePointerCapture(row);
                if (dispatcher && withinNode(dispatcher->focusedArea(), &row))
                    dispatcher->setFocus(replacement);
            })));
        sidebar =
            static_cast<Sidebar *>(scene->addChild(std::make_unique<Sidebar>(model, callback)));
        people = static_cast<People *>(scene->addChild(
            std::make_unique<People>(model, callback, [this](SidebarMenuInvocation invocation) {
                run(std::move(invocation.command), std::move(invocation.pointer));
            })));
        for (auto &divider : navigationDividers) {
            divider = static_cast<Box *>(scene->addChild(std::make_unique<Box>()));
            divider->setHitTestVisible(false);
        }
        for (std::size_t i = 0; i < widthHandles.size(); ++i) {
            auto handle = std::make_unique<InputArea>();
            handle->setZIndex(100);
            handle->setAcceptedButtons(InputArea::buttonMask(BTN_LEFT));
            handle->setCursorShape(26); // Native Wayland ew-resize.
            handle->setFocusable(true);
            handle->setFocusOnPointerPress(false);
            handle->setTabFocusKey(i == 0 ? "server-rail-resize" : "channel-sidebar-resize");
            handle->setTooltip(i == 0 ? "Resize server rail · Left/Right adjusts width"
                                      : "Resize channel sidebar · Left/Right adjusts width");
            handle->setOnPress([this, i](const InputArea::PointerData &event) {
                if (event.pressed) {
                    widthDrag = i;
                    widthDragX = event.sceneX;
                    widthDragStart = (i == 0 ? rail->width() : sidebar->width()) / scale;
                    widthDragMode = navigationMode;
                    widthDragSceneX.reset();
                    widthDragChanged = false;
                } else if (widthDrag == i) {
                    applyWidthDrag(event.sceneX);
                    finishWidthDrag();
                }
            });
            handle->setOnMotion([this, i](const InputArea::PointerData &event) {
                if (widthDrag == i) {
                    float sceneX = 0, sceneY = 0;
                    Node::mapToScene(widthHandles[i], event.localX, event.localY, sceneX, sceneY);
                    widthDragSceneX = sceneX;
                    if (window.requestFrame)
                        window.requestFrame();
                }
            });
            handle->setOnCancel([this] { finishWidthDrag(); });
            handle->setOnFocusGain(
                [this, i] { navigationDividers[i]->setFill(themeForegroundColor("secondary")); });
            handle->setOnFocusLoss([this, i] {
                navigationDividers[i]->setFill(
                    withAlpha(themeColor("outline_variant"), .18f * themeSurfaceAlpha()));
            });
            handle->setOnKeyDown([this, i](const InputArea::KeyData &event) {
                if (event.modifiers == 0 &&
                    (event.sym == XKB_KEY_Left || event.sym == XKB_KEY_Right)) {
                    if (widthDrag)
                        retirePointerCapture();
                    const float current = (i == 0 ? rail->width() : sidebar->width()) / scale;
                    if (resizePanel(i, current + (event.sym == XKB_KEY_Right ? 8.f : -8.f)))
                        queue(model, "save");
                }
            });
            widthHandles[i] = static_cast<InputArea *>(scene->addChild(std::move(handle)));
        }
        jump = static_cast<JumpOverlay *>(scene->addChild(std::make_unique<JumpOverlay>(*sidebar)));
        jump->setZIndex(1400);
        jump->setVisible(false);
        jump->setRetainsFocusOnPointerRelease(true);
        jump->setOnClick([this](const InputArea::PointerData &) {
            finishJump(false);
            refresh();
        });
        jump->setOnAxisHandler([this](const InputArea::PointerData &event) {
            if (!jumpOpen)
                return false;
            if (event.axis == 0) {
                sidebar->scrollHintCandidates(event.scrollDelta(52 * scale));
                jump->markLayoutDirty();
                refresh();
            }
            // A refresh may close the mode; never retain a gesture on its hidden overlay.
            return jumpOpen;
        });
        createPalette();
        dialogs = static_cast<Dialogs *>(
            scene->addChild(std::make_unique<Dialogs>(model, [this](std::string command) {
                if (command == "cancel-chat-summary")
                    cancelChatSummary();
                else
                    pending.push_back(std::move(command));
            })));
        dialogs->setZIndex(1100);
        createUploadPanel();
        static constexpr std::array<std::uint32_t, 8> edges = {5, 1, 9, 8, 10, 2, 6, 4};
        for (std::size_t i = 0; i < edges.size(); ++i) {
            auto edge = std::make_unique<InputArea>();
            edge->setZIndex(1200);
            edge->setOnPress([this, value = edges[i]](const InputArea::PointerData &e) {
                if (e.pressed && e.button == BTN_LEFT && window.beginResize)
                    window.beginResize(e.serial, value);
            });
            resizeEdges[i] = static_cast<InputArea *>(scene->addChild(std::move(edge)));
        }
        // Workspace has already reconciled and published the restored pane.
        publishedActive = model.activeBuffer;
        if (const auto it = model.settings.workspace.find("selected_server");
            it != model.settings.workspace.end())
            selectedServer = it->second;
        for (const auto &[key, value] : model.settings.workspace)
            if (key.starts_with("last_buffer:"))
                lastServerBuffer.emplace(key.substr(12), value);
        model.bufferWillRename = [this](const std::string &oldId, const std::string &newId) {
            beforeBufferRename(oldId, newId);
        };
        model.bufferRenamed = [this](const std::string &oldId, const std::string &newId) {
            remapBuffer(oldId, newId);
        };
    }
    ~Impl() {
        if (auto *manager = scene->animationManager())
            manager->cancelForOwner(scene.get());
        uploadAlive.reset();
        if (payloadClipboard && uploadPayloadRequest)
            payloadClipboard->cancelPayload(uploadPayloadRequest);
        editors.setOnImageUploadRequested({});
        editors.setReplyReadable({});
        editors.setOnEditingStateChanged({});
        editors.setOnUploadRequested({});
        closeUploadMenu();
        model.bufferWillRename = {};
        model.bufferRenamed = {};
        if (scene->popupContext())
            scene->popupContext()->closeSelectDropdown();
        if (picker)
            picker->hide();
        editors.setOverlayHost(nullptr);
        shutdownMedia();
        scene.reset();
    }
    void createPalette();
    void showPalette(bool universal);
    void rebuildMatches(bool keepSelection = false);
    void rebuildPaletteRows();
    void choose();
    void dismissPalette(bool restorePreviousFocus = false);
    void startJump();
    void updateJumpCandidates();
    void finishJump(bool committed, std::string buffer = {});
    bool restoreJumpFocus(bool afterLayout);
    bool completeJumpRestore();
    bool synchronizeInput(bool geometryPending = false);
    bool synchronizeKeyInput(std::uint32_t sym);
    bool synchronizePointerInput(float x, float y, bool targetInput, bool pendingReplay = true);
    void updateRegularPanelModes();
    void layoutPanels(WorkspaceRect area, float railWidth, float navigationWidth, float peopleWidth,
                      bool panelResize);
    bool isUnreadChat(const Buffer &buffer) const {
        return (buffer.kind == "channel" || buffer.kind == "query") &&
               (visibleUnreadCount(model.settings, buffer) > 0 ||
                ui_logic::hasUnreadMention(model, buffer));
    }
    bool hasUnreadChat() const {
        return std::any_of(model.buffers.begin(), model.buffers.end(), [this](const auto &entry) {
            return isUnreadChat(entry.second);
        });
    }
    bool motionEnabled() const {
        return model.settings.fx != FxLevel::Off && !model.settings.reducedMotion;
    }
    void openPanel(Node &panel) {
        if (auto *manager = panel.animationManager()) {
            manager->cancelForOwner(&panel);
            panel.setOpacity(motionEnabled() ? .6f : 1.f);
            if (motionEnabled())
                manager->animate(
                    .6f, 1.f, 150.f, Easing::EaseOutCubic,
                    [&panel](float value) { panel.setOpacity(value); }, {}, &panel);
        } else
            panel.setOpacity(1.f);
    }
    void resetPanelOpacity(Node &panel) {
        if (auto *manager = panel.animationManager())
            manager->cancelForOwner(&panel);
        panel.setOpacity(1.f);
    }
    bool resizePanel(std::size_t panel, float logicalWidth);
    void applyWidthDrag(float sceneX);
    void finishWidthDrag();
    void cancelPointerCapture();
    void retirePointerCapture();
    void retireSubtreePointerCapture(Node &subtree);
    void retireHiddenPointerCapture();
    void retirePanel(Node &panel, InputArea *replacement, bool hidden);
    void composerEdited(std::uint64_t paneId);
    bool transcriptOwnsFocus() const;
    bool messageCommand(std::string_view command);
    bool pickerOpen() const { return reactionTarget || textInsertion; }
    void showPicker(std::string_view title, emoji::Picker::Search search = {});
    void showReactionPicker(TranscriptMessageTarget target);
    PaneState *textInsertionPane(std::uint64_t pane, const std::string &buffer);
    void showInsertText(std::uint64_t pane, const std::string &buffer);
    void validateTextInsertion();
    void finishPicker(std::string glyph = {}, bool restoreFocus = true);
    bool statusControlsAvailable() const;
    void summarizeChat(const Buffer &, std::string_view intent);
    void openChatSummaries(bool newest = false);
    void cancelChatSummary();
    void pollChatSummary();
    void run(std::string command, std::optional<InputArea::PointerData> pointer = {});
    void drainPending();
    void focus(std::uint64_t id, bool focusComposer = true);
    void changeBuffer(std::string_view id);
    void beforeBufferRename(std::string_view oldId, std::string_view newId);
    void remapBuffer(std::string_view oldId, std::string_view newId);
    void menu(Node &, std::vector<ContextMenuEntry>, std::vector<std::string>,
              std::optional<InputArea::PointerData> pointer = {});
    void paneMenu(std::uint64_t id, Node &anchor, bool includeHiddenTools,
                  std::optional<InputArea::PointerData> pointer = {});
    void runFurnace(FurnaceGame, std::string_view boundBuffer);
    void runRide(std::string_view game, std::string_view boundBuffer);
    BufferChromeCallbacks chromeCallbacks();
    void showTopic(std::uint64_t, Node &);
    void dismissTopic(bool restoreFocus = true);
    void nickMenu(std::string_view buffer, std::string_view nick,
                  std::optional<InputArea::PointerData> pointer = {});
    void selectServer(std::string_view name);
    void persistShell();
    bool uploadTrustCurrent() const {
        if (usesNetworkProxy(model, uploadSource))
            return false;
        if (uploadAuthorizationRevoked)
            return false;
        if (uploadConfig.provider == UploadProvider::Soju)
            return uploadSojuAvailable();
        if (uploadConfig.provider == UploadProvider::Custom ||
            tokenUploadProvider(uploadConfig.provider)) {
            const auto &current = model.settings.uploads;
            return (uploadConfig.provider == UploadProvider::Custom ||
                    current.provider == uploadConfig.provider) &&
                   current.customEndpoint == uploadConfig.customEndpoint &&
                   current.username == uploadConfig.username &&
                   current.password == uploadConfig.password &&
                   current.passwordRef == uploadConfig.passwordRef;
        }
        return true;
    }
    bool uploadSojuAvailable() const {
        return uploadSoju && sojuFileHostContextCurrent(model, *uploadSoju);
    }
    bool uploadMenuCurrent() const {
        return uploadMenuAnchor &&
               ((uploadMenuAnchor == uploadButtons[6] &&
                 (uploadStage == UploadStage::Editing || uploadStage == UploadStage::Review ||
                  uploadStage == UploadStage::Error)) ||
                editors.uploadSourceCurrent(uploadMenuPane, uploadOrigin, uploadMenuAnchor));
    }
    void closeUploadMenu() {
        if (!uploadMenuAnchor)
            return;
        ++uploadMenuGeneration;
        uploadMenuAnchor = nullptr;
        uploadMenuDismissed = false;
        if (uploadStage == UploadStage::Closed) {
            uploadBytes.clear();
            uploadMime.clear();
            uploadSourceKind = UploadSource::File;
        }
        if (scene->popupContext())
            scene->popupContext()->closeSelectDropdown();
    }
    void createUploadPanel();
    void showUploadMenu(std::uint64_t, const std::string &, Node &,
                        std::optional<InputArea::PointerData>);
    void showUploadHosts();
    void selectUploadHost(std::size_t value);
    void beginUploadSource();
    void prepareUploadBytes();
    bool chatControl(std::string_view command, std::string_view buffer) {
        if (command == "toggle-fools" || command == "show-fools" || command == "hide-fools" ||
            command == "individual-fools") {
            const auto source = model.buffers.find(std::string(buffer));
            if (source == model.buffers.end() ||
                (source->second.kind != "channel" && source->second.kind != "query"))
                return true;
            auto &overrides = model.settings.bufferFools;
            const auto &target = source->second.target;
            if (command == "individual-fools") {
                if (const auto legacy = overrides.find(target); legacy != overrides.end()) {
                    // Retire this target-only setting without clearing the choice in other chats.
                    const bool shown = legacy->second;
                    for (const auto &[id, chat] : model.buffers)
                        if (chat.target == target &&
                            (chat.kind == "channel" || chat.kind == "query"))
                            overrides.try_emplace(id, shown);
                    for (const auto &profile : model.servers)
                        overrides.try_emplace(
                            profile.name + "/" +
                                irc::casefold(target, foolCaseMapping(model, profile.name)),
                            shown);
                    overrides.erase(legacy);
                }
                overrides.erase(source->first);
            } else {
                const bool shown = foolBufferOverride(model.settings, source->first, target)
                                       .value_or(model.settings.foolDisplay == FoolDisplay::Shown);
                overrides[source->first] =
                    command == "show-fools" || (command == "toggle-fools" && !shown);
            }
            if (scene->popupContext())
                scene->popupContext()->closeSelectDropdown();
            if (reactionTarget)
                finishPicker();
            media->invalidate();
            queue(model, "save");
            return true;
        }
        if (command.starts_with("notification-level:")) {
            queue(model, "notification_buffer", std::string(buffer), std::string(command.substr(19)));
            return true;
        }
        const bool mute = command == "mute-buffer" || command == "unmute-buffer";
        const bool archive = command == "archive-buffer" || command == "unarchive-buffer";
        const bool pin = command == "pin-buffer" || command == "unpin-buffer";
        if (!mute && !archive && !pin)
            return false;
        const auto source = model.buffers.find(std::string(buffer));
        if (source != model.buffers.end() &&
            (source->second.kind == "channel" || source->second.kind == "query"))
            queue(model,
                  pin    ? "pin_buffer"
                  : mute ? "mute_buffer"
                         : "archive_buffer",
                  source->first,
                  command == "pin-buffer" || command == "mute-buffer" || command == "archive-buffer"
                      ? "on"
                      : "off");
        return true;
    }
    void uploadAction(std::string_view);
    void pollUpload();
    void syncUploadPanel();
    bool focusUploadEditor() {
        if (!uploadFocusRequested)
            return false;
        if (uploadStage != UploadStage::Editing) {
            uploadFocusRequested = false;
            return false;
        }
        if (!dispatcher || !windowActive || !visibleWithinNode(uploadText, scene.get()) ||
            paletteOpen || jumpOpen || pickerOpen() || topicSource ||
            (dialogs && dialogs->active()) || (media && media->modalActive()))
            return false;
        auto *previous = dispatcher->focusedArea();
        auto *native = nativeInputFor(previous);
        if (previous != uploadText->inputArea() &&
            (editors.composing() || (native && native->composing())))
            return false;
        uploadFocusRequested = false;
        for (auto &[id, pane] : workspace.panes)
            pane.focusComposer = false;
        dispatcher->setFocus(uploadText->inputArea());
        return dispatcher->focusedArea() != previous;
    }
    void pruneViews();
    void syncViews();
    enum class ShellResize { None, Panel, Viewport };
    void refresh(ShellResize resize = ShellResize::None);
    void observeLocalResets();
    bool repairFocus();
    bool key(const InputArea::KeyData &, std::uint32_t physicalKey, bool repeat);
    bool replyReadable(std::uint64_t, const std::string &) const;
    void mediaChanged();
    void shutdownMedia();
};

struct Ui::Impl::PaneView final : Node {
    Impl &ui;
    PaneState &pane;
    Box *conversationSurface = nullptr;
    BufferTitleLine *titleLine = nullptr;
    Box *titleDivider = nullptr;
    TranscriptView *transcript = nullptr;
    SummaryPane *summaryPane = nullptr;
    HalfpipeDock *halfpipe = nullptr;
    BmxDock *bmx = nullptr;
    DoomDock *doom = nullptr;
    float halfpipeHeight = 0, bmxHeight = 0, doomHeight = 0;
    Node *composer = nullptr, *furnaceHud = nullptr;
    Node *replyHost = nullptr;
    ScrollView *welcomeScroll = nullptr;
    Flex *welcome = nullptr;
    Label *welcomeTitle = nullptr, *welcomeBody = nullptr;
    enum WelcomeAction { Add, Manage, Edit, Review, Retry, Stop, Log, Soju, Networks, Join, Dm };
    std::array<Button *, Dm + 1> welcomeButtons{};
    Flex *welcomeActions = nullptr, *conversationActions = nullptr;
    Input *conversationTarget = nullptr;
    Label *conversationFeedback = nullptr;
    std::string formError;
    float userScale = 1;
    PaneView(Impl &owner, PaneState &state) : ui(owner), pane(state) {
        setClipChildren(true);
        conversationSurface = static_cast<Box *>(addChild(std::make_unique<Box>()));
        conversationSurface->setHitTestVisible(false);
        titleLine = static_cast<BufferTitleLine *>(
            addChild(std::make_unique<BufferTitleLine>(ui.model, ui.chromeCallbacks())));
        titleDivider = static_cast<Box *>(titleLine->addChild(std::make_unique<Box>()));
        titleDivider->setHitTestVisible(false);
        transcript = static_cast<TranscriptView *>(addChild(std::make_unique<TranscriptView>(
            ui.model, pane, ui.clipboard,
            [this](std::string command) { ui.pending.push_back(std::move(command)); },
            [this](std::uint64_t id) { ui.focus(id); })));
        transcript->setMentionHost(*titleLine);
        transcript->setMediaPreviewController(ui.media.get());
        transcript->setOnNickMenu(
            [this](std::string command, std::optional<InputArea::PointerData> pointer) {
                ui.run(std::move(command), std::move(pointer));
            });
        transcript->setOnQuote([this](std::string_view buffer, std::string_view text) {
            return ui.editors.prependQuote(pane, buffer, text);
        });
        if (ui.dispatcher) {
            titleLine->setInputDispatcher(*ui.dispatcher);
            transcript->setInputDispatcher(*ui.dispatcher);
        }
        composer = addChild(ui.editors.composer(pane));
        furnaceHud = addChild(std::make_unique<Node>());
        furnaceHud->setVisible(false);
        transcript->setFurnaceHost(ui.furnace, *furnaceHud, [this](bool restore) {
            syncGameChrome();
            if (restore && ui.workspace.focused == pane.id && ui.windowActive)
                ui.focus(pane.id);
        });
        replyHost = addChild(std::make_unique<Node>());
        ui.editors.setReplyHost(pane.id, replyHost);
        welcomeScroll = static_cast<ScrollView *>(addChild(std::make_unique<ScrollView>()));
        welcomeScroll->setViewportPaddingH(0);
        welcomeScroll->setViewportPaddingV(0);
        welcomeScroll->setReserveScrollbarGutter(true);
        auto content = ui::column({.align = FlexAlign::Stretch, .gap = 12},
                                  ui::label({.out = &welcomeTitle, .maxLines = 0}),
                                  ui::label({.out = &welcomeBody, .maxLines = 0}));
        welcome = content.get();
        auto actions = ui::row({.gap = 6});
        auto chatActions = ui::row({.gap = 6});
        welcomeActions = actions.get();
        conversationActions = chatActions.get();
        welcomeActions->setWrap(true);
        conversationActions->setWrap(true);
        const auto addButton = [this](Flex &row, WelcomeAction action, const char *text,
                                      const char *key) {
            auto button = std::make_unique<Button>();
            if (action == Add || action == Join)
                button->setVariant(ButtonVariant::Primary);
            button->setText(text);
            button->setTabStop(true);
            button->inputArea()->setTabFocusKey(key);
            button->setOnClick([this, action] { useWelcomeAction(action); });
            welcomeButtons[action] = static_cast<Button *>(row.addChild(std::move(button)));
        };
        addButton(*actions, Add, "Add connection", "welcome-add");
        addButton(*actions, Manage, "Manage connections", "welcome-manage");
        addButton(*actions, Edit, "Edit details", "onboarding-edit");
        addButton(*actions, Review, "Review certificate…", "onboarding-review-certificate");
        addButton(*actions, Retry, "Retry", "onboarding-retry");
        addButton(*actions, Stop, "Stop", "onboarding-stop");
        addButton(*actions, Log, "View server log", "onboarding-log");
        addButton(*actions, Soju, "Manage Soju networks", "onboarding-soju");
        addButton(*actions, Networks, "Show networks", "onboarding-networks");
        addButton(*chatActions, Join, "Join a channel", "onboarding-join");
        addButton(*chatActions, Dm, "Open a DM", "onboarding-dm");
        content->addChild(std::move(actions));
        content->addChild(ui::input({.out = &conversationTarget,
                                     .placeholder = "Channel or nickname",
                                     .onChange =
                                         [this](const std::string &) {
                                             formError.clear();
                                             conversationTarget->setInvalid(false);
                                         },
                                     .onSubmit =
                                         [this](const std::string &target) {
                                             const auto network = onboardingNetwork();
                                             if (network && !target.empty() &&
                                                 network->channelTypes.contains(target.front()))
                                                 useWelcomeAction(Join);
                                             else
                                                 useWelcomeAction(Dm);
                                         }}));
        conversationTarget->setMinLayoutWidth(0);
        conversationTarget->inputArea()->setTabFocusKey("onboarding-target");
        conversationTarget->inputArea()->setTooltip(
            "Enter one channel (such as #help) or a nickname");
        content->addChild(std::move(chatActions));
        content->addChild(ui::label({.out = &conversationFeedback, .maxLines = 0}));
        welcomeScroll->content()->addChild(std::move(content));
        welcomeScroll->content()->setAlign(FlexAlign::Stretch);
        welcome->setFillWidth(true);
    }
    ~PaneView() override { ui.editors.setReplyHost(pane.id, nullptr); }
    template <class Dock, class... Args>
    Dock &openRide(Dock *PaneView::*slot, std::string_view command, Args &&...args) {
        auto *&ride = this->*slot;
        if (!ride) {
            const auto compose = [this] {
                if (ui.workspace.focused == pane.id && ui.windowActive) {
                    ui.focus(pane.id);
                    ui.editors.sync();
                }
            };
            auto dock = std::make_unique<Dock>(
                std::string(command) + ":" + std::to_string(pane.id) + ":", compose,
                [this, slot, compose] {
                    auto *current = this->*slot;
                    const bool ownsFocus =
                        ui.dispatcher && withinNode(ui.dispatcher->focusedArea(), current);
                    closeRide(current);
                    if (ownsFocus)
                        compose();
                },
                [this] {
                    if (ui.window.requestFrame)
                        ui.window.requestFrame();
                });
            dock->setZIndex(1);
            const auto &siblings = children();
            const auto before =
                std::ranges::find(siblings, composer, [](const auto &node) { return node.get(); });
            ride = static_cast<Dock *>(
                insertChildAt(std::distance(siblings.begin(), before), std::move(dock)));
            ride->setPlayable(true, 0, userScale);
        }
        ride->start(pane.buffer, std::forward<Args>(args)...);
        return *ride;
    }
    void closeRide(auto *ride) {
        if (!ride || !ride->open())
            return;
        ui.retireSubtreePointerCapture(*ride);
        ride->close();
    }
    void withRide(auto &&use) const {
        if (halfpipe && halfpipe->open())
            use(*halfpipe);
        else if (bmx && bmx->open())
            use(*bmx);
        else if (doom && doom->open())
            use(*doom);
    }
    void syncGameChrome() {
        const auto *game = transcript->gameSurface();
        const bool action = game && game->actionGame();
        for (auto *part : {composer, replyHost}) {
            part->setOpacity(action ? 0.f : 1.f);
            part->setHitTestVisible(!action);
            part->setExcludeSubtreeFromTabOrder(action);
        }
    }
    const ServerConfig *onboardingProfile() const {
        const auto &model = ui.model;
        if (model.onboardingNetwork.empty())
            return nullptr;
        const auto buffer = model.buffers.find(pane.buffer);
        if (buffer == model.buffers.end() || buffer->second.kind != "server")
            return nullptr;
        const auto profile =
            std::find_if(model.servers.begin(), model.servers.end(), [&](const auto &server) {
                return server.name == buffer->second.server &&
                       (server.name == model.onboardingNetwork ||
                        server.sojuParent == model.onboardingNetwork);
            });
        return profile == model.servers.end() ? nullptr : &*profile;
    }

    const Network *onboardingNetwork() const {
        if (const auto *profile = onboardingProfile())
            if (const auto it = ui.model.networks.find(profile->name);
                it != ui.model.networks.end())
                return &it->second;
        return nullptr;
    }

    void useWelcomeAction(WelcomeAction action) {
        if (ui.workspace.focused != pane.id || ui.model.activeBuffer != pane.buffer ||
            !ui.statusControlsAvailable() || !welcomeScroll->visible() ||
            !welcomeButtons[action]->visible())
            return;
        if (action == Add || action == Manage) {
            if (!ui.model.buffers.contains(pane.buffer))
                ui.pending.emplace_back(action == Add ? "add-server" : "manage-networks");
            return;
        }
        const auto *profile = onboardingProfile();
        if (!profile)
            return;
        auto &model = ui.model;
        const auto *network = onboardingNetwork();
        if (action == Edit)
            ui.pending.push_back("server:" + profile->name);
        else if (action == Review)
            ui.pending.push_back("review-certificate:" + profile->name);
        else if (action == Retry || action == Stop)
            queue(model, action == Retry ? "connect" : "disconnect", {}, profile->name);
        else if (action == Log)
            ui.pending.push_back("open-server-log:" + profile->name);
        else if (action == Soju)
            ui.pending.push_back("soju-manage:" + profile->name);
        else if (action == Networks) {
            model.settings.workspace["soju-group:" + profile->name] = "expanded";
            if (!ui.workspace.serverRailVisible)
                ui.pending.emplace_back("toggle-networks");
            else
                queue(model, "save");
        } else if (network && network->state == "Ready" && !profile->sojuAccount &&
                   network->firstChannel.empty() && !conversationTarget->composing()) {
            const auto &target = conversationTarget->value();
            const bool channel = target.size() > 1 && network->channelTypes.contains(target[0]) &&
                                 std::none_of(target.begin(), target.end(), [](unsigned char c) {
                                     return c <= ' ' || c == ',' || c == '\x7f';
                                 });
            if (action == Join ? !channel : !irc::validNickname(target)) {
                formError = action == Join ? "Enter one valid channel name, such as #help."
                                           : "Enter one valid IRC nickname.";
                conversationTarget->setInvalid(true);
                if (ui.dispatcher)
                    ui.dispatcher->setFocus(conversationTarget->inputArea());
                return;
            }
            formError.clear();
            conversationTarget->setInvalid(false);
            if (action == Join)
                queue(model, "onboarding-join", profile->name, target);
            else {
                queue(model, "query", pane.buffer, target);
                model.onboardingNetwork.clear();
            }
        }
    }

    void syncWelcome(const ServerConfig *profile) {
        const auto *network = profile ? onboardingNetwork() : nullptr;
        std::string_view state = network ? std::string_view(network->state) : "Disconnected";
        if (network && network->retrying)
            state = "Retrying";
        else if (network && state == "Disconnected" && !network->error.empty())
            state = "Failed";
        const bool active = state == "Connecting" || state == "Registering" || state == "Retrying";
        const bool ready = state == "Ready";
        const bool chat = ready && profile && !profile->sojuAccount;
        const bool soju = ready && profile && profile->sojuAccount;
        const bool managementOnly = soju && profile->sasl.empty();
        const bool review =
            profile && !Dialogs::certificateReviewNetwork(ui.model, profile->name).empty();
        const bool sojuDiscovery = soju && network->caps.contains("soju.im/bouncer-networks");
        const bool catalog = sojuDiscovery && network->sojuDiscoveryComplete;
        const bool retrySoju =
            soju && (!sojuDiscovery || (!catalog && !network->sojuMutationError.empty()));
        const bool pendingJoin = chat && !network->firstChannel.empty();
        std::string body;
        if (profile) {
            welcomeTitle->setText(std::string(state) + " · " +
                                  std::string(serverDisplayName(ui.model, profile->name)));
            if (state == "Connecting")
                body = "Opening the connection to the server.";
            else if (state == "Registering")
                body = "Waiting for the server to finish registration.";
            else if (state == "Retrying")
                body = "Waiting to retry automatically. Stop cancels the next attempt.";
            else if (state == "Failed")
                body = review ? "Review the certificate before trusting this connection."
                              : "Check your connection details, or retry.";
            else if (soju) {
                body = network->nick.empty() ? "Soju account connected."
                                             : "Soju account connected as " + network->nick + ".";
                if (managementOnly)
                    body += " This account is set to management only. Configure SASL in Edit "
                            "details to attach IRC networks.";
                if (!sojuDiscovery)
                    body += " This server does not support Soju network discovery.";
                else if (catalog) {
                    if (network->sojuNetworks.empty())
                        body += " No IRC networks were found. Add one in Manage Soju networks.";
                    else if (!managementOnly)
                        body += " Choose an IRC network in the Networks rail. To attach a "
                                "disabled network, use Manage Soju networks.";
                } else if (!network->sojuMutationError.empty())
                    body += " " + network->sojuMutationError + ". Retry the account connection.";
                else
                    body += " Discovering IRC networks…";
            } else if (chat) {
                body = network->nick.empty() ? "Connected." : "Connected as " + network->nick + ".";
                body += " Enter a channel name or nickname to start a conversation.";
            } else
                body = "This connection is offline. Retry to connect.";
            if (network && !network->error.empty())
                body.append("\n").append(network->error);
            welcomeBody->setText(body);
        } else {
            welcomeTitle->setText("Welcome to BlastIRC");
            welcomeBody->setText("Add a connection to start chatting.");
        }
        const std::array shown = {!profile,
                                  !profile && !ui.model.servers.empty(),
                                  profile != nullptr,
                                  review,
                                  profile &&
                                      ((!active && !ready) || state == "Retrying" || retrySoju),
                                  profile && (active || ready),
                                  profile != nullptr,
                                  soju,
                                  catalog && !managementOnly && !network->sojuNetworks.empty(),
                                  chat,
                                  chat};
        for (std::size_t i = 0; i < welcomeButtons.size(); ++i) {
            auto *button = welcomeButtons[i];
            if (!shown[i] && button->visible())
                ui.retireSubtreePointerCapture(*button);
            button->setVisible(shown[i]);
            button->setExcludeSubtreeFromTabOrder(!shown[i]);
            if (shown[i]) {
                button->setFontSize(14 * userScale);
                button->label()->setFontWeight(themeUiFont().weight);
            }
        }
        welcomeButtons[Join]->setEnabled(!pendingJoin);
        welcomeButtons[Dm]->setEnabled(!pendingJoin);
        conversationActions->setVisible(chat);
        if (!chat && conversationTarget->visible())
            ui.retireSubtreePointerCapture(*conversationTarget);
        conversationTarget->setVisible(chat);
        conversationTarget->setExcludeSubtreeFromTabOrder(!chat);
        conversationTarget->setFontFamily(themeUiFont().family);
        conversationTarget->setFontFeatures(themeUiFont().features);
        conversationTarget->setFontWeight(themeUiFont().weight);
        conversationTarget->setFontSize(14 * userScale);
        conversationTarget->setControlHeight(34 * userScale);
        conversationTarget->setFrameRadius(themeCornerRadius());
        std::string feedback;
        if (chat) {
            if (!formError.empty())
                feedback = formError;
            else if (pendingJoin)
                feedback =
                    "Waiting for the server to confirm joining " + network->firstChannel + "…";
            else if (!network->firstChannelError.empty())
                feedback = network->firstChannelError +
                           "\nCheck the channel name or view the server log, then try again.";
        }
        conversationFeedback->setText(feedback);
        conversationFeedback->setVisible(!feedback.empty());
        welcome->setGap(12 * userScale);
        welcomeActions->setGap(6 * userScale);
        conversationActions->setGap(6 * userScale);
        for (auto *label : {welcomeTitle, welcomeBody, conversationFeedback}) {
            label->setFontFamily(themeUiFont().family);
            label->setFontFeatures(themeUiFont().features);
            label->setFontWeight(themeUiFont().weight);
            label->setFontSize((label == welcomeTitle ? 22.f : 14.f) * userScale);
            label->setColor(themeForegroundColor("on_surface"));
        }
    }

    void sync(const WorkspaceRect &rect, bool selected) {
        place(*this, rect);
        setVisible(selected);
        setExcludeSubtreeFromTabOrder(!selected);
        transcript->setWindowActive(ui.windowActive);
        titleLine->sync(pane, ui.workspace.focused == pane.id, ui.scale, ui.peopleRegularMode,
                        ui.navigationMode);
        if (!selected) {
            withRide([](auto &ride) { ride.pause(); });
            transcript->setFurnaceContext(false, ui.windowActive);
            syncGameChrome();
            transcript->setReadEligible(false);
            ui.editors.setComposerHeightLimit(pane.id, 0);
            return;
        }
        userScale = ui.scale;
        const auto found = ui.model.buffers.find(pane.buffer);
        const bool exists = found != ui.model.buffers.end();
        const bool summary = exists && found->second.kind == "summary";
        const bool readOnly = summary || (exists && (found->second.kind == "search" ||
                                                     found->second.kind == "mentions"));
        const auto *setup = onboardingProfile();
        const bool guide = setup || !exists;
        conversationSurface->setFill(themeSurfaceColor("surface_container_low"));
        conversationSurface->setRadius(themeCornerRadius());
        titleDivider->setFill(withAlpha(themeColor("outline_variant"), .25f * themeSurfaceAlpha()));
        if ((guide || summary) && transcript->visible())
            ui.retireSubtreePointerCapture(*transcript);
        if (summary && !summaryPane)
            summaryPane = static_cast<SummaryPane *>(addChild(std::make_unique<SummaryPane>()));
        if (summaryPane) {
            if (!summary && summaryPane->visible())
                ui.retireSubtreePointerCapture(*summaryPane);
            summaryPane->setVisible(summary && !guide);
            summaryPane->setExcludeSubtreeFromTabOrder(!summary || guide);
            if (summary && !guide)
                summaryPane->sync(found->second, userScale);
        }
        const bool gamePane = !guide && !summary && ui.workspace.focused == pane.id;
        const bool gameInput = ui.windowActive && ui.statusControlsAvailable();
        bool dockOpen = false;
        withRide([&](auto &ride) {
            if (!exists || guide || !ride.activeFor(pane.buffer) ||
                (doom && doom->open() ? !doomBufferEligible(found->second)
                                      : found->second.kind != "channel" || found->second.archived)) {
                closeRide(&ride);
                return;
            }
            dockOpen = true;
            if (!gamePane || !gameInput || !ui.dispatcher ||
                !withinNode(ui.dispatcher->focusedArea(), &ride))
                ride.pause();
            ride.sync(ui.model.now, !ui.motionEnabled());
        });
        transcript->setFurnaceContext(gamePane && !dockOpen, gameInput);
        if (!gameInput)
            if (auto *game = transcript->gameSurface(); game && !game->actionGame())
                game->pause();
        transcript->setVisible(exists && !guide && !summary);
        transcript->setReadEligible(!guide && !readOnly && ui.windowActive &&
                                    ui.conversationFocus == pane.id &&
                                    ui.workspace.focused == pane.id && selected && !ui.paletteOpen &&
                                    !ui.jumpOpen && !ui.pickerOpen() && !ui.dialogs->active());
        if (ui.paletteOpen || ui.jumpOpen || ui.pickerOpen() || ui.dialogs->active() ||
            ui.topicSource || ui.uploadStage != UploadStage::Closed || ui.media->modalActive())
            transcript->cancelAutoscroll();
        if (!summary)
            transcript->sync();
        syncGameChrome();
        composer->setVisible(exists && !readOnly && !guide);
        if (!guide && welcomeScroll->visible())
            ui.retireSubtreePointerCapture(*welcomeScroll);
        welcomeScroll->setVisible(guide);
        welcomeScroll->setExcludeSubtreeFromTabOrder(!guide);
        if (guide)
            syncWelcome(setup);
    }

  protected:
    void doLayout(Renderer &renderer) override {
        const float s = userScale;
        const float paddingY = conversationPaddingY(height(), s);
        const bool shortPane = paddingY == 0;
        const float paddingX = (shortPane ? 8.f : panePaddingX) * s;
        const float panelGap = (shortPane ? 6.f : 12.f) * s;
        const float left = paddingX;
        const float innerWidth = std::max(0.f, width() - 2 * left);
        place(*conversationSurface, 0, 0, width(), height());
        titleLine->setCompact(shortPane);
        LayoutConstraints titleConstraints = LayoutConstraints::unconstrained();
        titleConstraints.setExactWidth(width());
        const float headerHeight = std::min(titleLine->measure(renderer, titleConstraints).height,
                                            std::max(0.f, height()));
        place(*titleLine, 0, 0, width(), headerHeight);
        place(*titleDivider, left, std::max(0.f, headerHeight - 1.f), innerWidth,
              std::min(1.f, headerHeight));
        const float headerTop = headerHeight + panelGap;
        const float dockHeight = ui.media->layoutAudioDock(
            *this, left, headerTop, innerWidth, std::max(0.f, height() - headerTop - 96 * s), s);
        const float top = headerTop + (dockHeight > 0 ? dockHeight + panelGap : 0);
        const float available = std::max(0.f, height() - top);
        if (summaryPane && summaryPane->visible()) {
            ui.editors.setComposerHeightLimit(pane.id, 0);
            replyHost->setVisible(false);
            place(*summaryPane, left, top, innerWidth, available);
            Node::doLayout(renderer);
            return;
        }
        const bool composing = composer->visible();
        const auto activeBuffer = ui.model.buffers.find(pane.buffer);
        const float messageSize = activeBuffer == ui.model.buffers.end()
                                      ? messageTextSize(ui.model.settings, Buffer{})
                                      : messageTextSize(ui.model.settings, activeBuffer->second);
        const float historyRow = renderer.fontRowExtent(messageSize, themeMessageFont());
        const float replyHeight = composing && !pane.reply.empty()
                                      ? ui.editors.replyContextHeight(pane.id, renderer, innerWidth)
                                      : 0;
        const float replySpace = replyHeight > 0 ? replyHeight + 4 * s : 0;
        const float historyMinimum = 2 * historyRow + 12 * s;
        const float preferredMaximum =
            std::max(0.f, available - 2 * paddingY - historyMinimum - panelGap - replySpace);
        const float preferredBudget =
            std::max(std::max(32.f, 32 * s), std::min(available * .5f, preferredMaximum));
        const float minimumComposer =
            composing
                ? ui.editors.minimumComposerHeight(pane.id, renderer, innerWidth, preferredMaximum)
                : 0;
        const float composerBudget = std::min(
            std::max(preferredBudget, minimumComposer),
            std::max(0.f, available - 2 * paddingY - historyMinimum - panelGap - replySpace));
        ui.editors.setComposerHeightLimit(pane.id, composing ? composerBudget : 0);
        LayoutConstraints editorConstraints = LayoutConstraints::unconstrained();
        editorConstraints.setExactWidth(std::max(1.f, innerWidth));
        const float desiredComposer =
            composing ? composer->measure(renderer, editorConstraints).height : 0;
        const float composerCardHeight = composing ? std::min(desiredComposer + 2 * paddingY,
                                                              std::max(0.f, available - replySpace))
                                                   : 0;
        const float composerPadding = std::min(paddingY, composerCardHeight / 2);
        const float composerHeight = std::max(0.f, composerCardHeight - 2 * composerPadding);
        const float composerGap =
            composing
                ? std::min(panelGap, std::max(0.f, available - composerCardHeight - replySpace))
                : 0;
        const float historyHeight = std::max(0.f, available - composerCardHeight - composerGap);
        const float composerY = top + historyHeight + composerGap;
        const float replyY = composerY + composerPadding - replySpace;
        const float beforeReply = replyHeight > 0 ? replyY - panelGap : composerY;
        const float dockBottom = std::min(top + historyHeight, beforeReply);
        float chatHeight = historyHeight;
        float contextInset = std::max(0.f, replySpace - composerGap - composerPadding);
        const auto placeRide = [&](auto *ride, float height, std::optional<float> maxOverscan) {
            const float transcriptReach = dockBottom - height - top;
            const float remainingHistory = transcriptReach - panelGap;
            const bool playable = height > 0 && remainingHistory >= 4 * historyRow + 12 * s;
            if (ride) {
                if (!playable && ride->visible())
                    ui.retireSubtreePointerCapture(*ride);
                const float paintReach = maxOverscan ? std::min(*maxOverscan, remainingHistory)
                                                     : transcriptReach;
                ride->setPlayable(playable, std::max(0.f, paintReach), s);
                if (ride->visible()) {
                    chatHeight = remainingHistory;
                    contextInset = 0;
                    place(*ride, left, dockBottom - height, innerWidth, height);
                }
            }
            return playable ? height : 0.f;
        };
        const float halfpipeSize = HalfpipeDock::heightFor(innerWidth, s);
        halfpipeHeight = placeRide(halfpipe, halfpipeSize, std::nullopt);
        bmxHeight = placeRide(bmx, BmxDock::heightFor(innerWidth, s), 112 * s);
        doomHeight = placeRide(doom, DoomDock::heightFor(innerWidth, s), 0);
        place(*transcript, left, top, innerWidth, chatHeight);
        transcript->setContextInset(contextInset);
        place(*replyHost, left, replyY, 0, 0);
        replyHost->setVisible(composing);
        place(*furnaceHud, left, composerY + composerPadding, innerWidth, composerHeight);
        for (const auto &reply : replyHost->children())
            reply->arrange(renderer, {0, 0, innerWidth, replyHeight});
        // setSize would pin this content-sized Flex to its previous measured height.
        composer->arrange(renderer,
                          {left, composerY + composerPadding, innerWidth, composerHeight});
        welcomeScroll->setContentScale(s);
        place(*welcomeScroll, left, top, std::min(innerWidth, 600 * s), available);
        Node::doLayout(renderer);
        // Transcript layout publishes the current unread mention position.
        if (titleLine->layoutDirty())
            titleLine->layout(renderer);
        syncGameChrome();
    }
};

bool Ui::Impl::replyReadable(std::uint64_t pane, const std::string &message) const {
    const auto found = views.find(pane);
    return found != views.end() && found->second->transcript->messageReadable(message);
}
void Ui::Impl::mediaChanged() {
    for (auto &[id, view] : views)
        view->transcript->invalidateMediaPreviews();
}
void Ui::Impl::shutdownMedia() {
    media->setChanged({});
    for (auto &[id, view] : views)
        view->transcript->setMediaPreviewController(nullptr);
    media->invalidate();
    media.reset();
}
void Ui::Impl::updateRegularPanelModes() {
    const float currentScale = ui_logic::userScale(model.settings.scale);
    const float outer = shellOuterPadding(width, height, currentScale);
    const float rail = workspace.serverRailVisible
                           ? fittedRailWidth(workspace, width, outer, currentScale) + outer
                           : 0.f;
    const float remaining = std::max(1.f, width - 2 * outer - rail);
    const float minimum = minimumChatWidth(currentScale);
    const auto pane = workspace.panes.find(workspace.focused);
    const auto buffer = pane == workspace.panes.end() ? model.buffers.end()
                                                      : model.buffers.find(pane->second.buffer);
    const bool channel = buffer != model.buffers.end() && buffer->second.kind == "channel";
    const auto modes = fitSidebarModes(
        workspace.navigationMode, channel ? model.settings.peopleMode : SidebarMode::Hidden,
        remaining, outer, currentScale, minimum,
        workspace.channelSidebarWidth().value_or(navigationExpandedExtent) * currentScale,
        workspace.compactChannelSidebarWidth().value_or(compactPanelExtent) * currentScale);
    navigationRegularMode = modes.first;
    peopleRegularMode = modes.second;
}
bool Ui::Impl::resizePanel(std::size_t panel, float logicalWidth) {
    if (!std::isfinite(logicalWidth) || jumpOpen || paletteOpen || dialogs->active())
        return false;
    float minimumChat = minimumChatWidth(scale);
    if (navigationMode == SidebarMode::Expanded)
        minimumChat = std::max(minimumChat, expandedNavigationChatWidth * scale);
    const float current = (panel == 0 ? rail->width() : sidebar->width()) / scale;
    const float maximum = current + std::max(0.f, conversationRect.width - minimumChat) / scale;
    logicalWidth = std::min(logicalWidth, maximum);
    const bool compact = (widthDrag ? widthDragMode : navigationMode) == SidebarMode::Compact;
    const float previous = panel == 0 ? workspace.serverRailWidth().value_or(current)
                           : compact  ? workspace.compactChannelSidebarWidth().value_or(current)
                                      : workspace.channelSidebarWidth().value_or(current);
    if (panel == 0)
        workspace.setServerRailWidth(logicalWidth);
    else if (compact)
        workspace.setCompactChannelSidebarWidth(logicalWidth);
    else
        workspace.setChannelSidebarWidth(logicalWidth);
    const float next = panel == 0 ? *workspace.serverRailWidth()
                       : compact  ? *workspace.compactChannelSidebarWidth()
                                  : *workspace.channelSidebarWidth();
    if (next == previous)
        return false;
    if (widthDrag)
        widthDragChanged = true;
    refresh(ShellResize::Panel);
    return true;
}
void Ui::Impl::applyWidthDrag(float sceneX) {
    widthDragSceneX.reset();
    if (!widthDrag)
        return;
    if (scale != ui_logic::userScale(model.settings.scale) || jumpOpen || paletteOpen ||
        dialogs->active()) {
        retirePointerCapture();
        return;
    }
    resizePanel(*widthDrag, widthDragStart + (sceneX - widthDragX) / scale);
}
void Ui::Impl::finishWidthDrag() {
    widthDragSceneX.reset();
    widthDrag.reset();
    if (std::exchange(widthDragChanged, false))
        queue(model, "save");
}
void Ui::Impl::cancelPointerCapture() {
    for (const auto &[id, view] : views)
        view->transcript->cancelAutoscroll();
    finishWidthDrag();
    if (pressedPointer[1].test(BTN_LEFT))
        suppressedPointer[1].set(BTN_LEFT);
    touchPanel = TouchPanel::None;
    if (dispatcher)
        dispatcher->cancelPointerCapture();
}
void Ui::Impl::retirePointerCapture() {
    for (std::size_t source = 0; source < pressedPointer.size(); ++source)
        suppressedPointer[source] |= pressedPointer[source];
    cancelPointerCapture();
}
void Ui::Impl::retireSubtreePointerCapture(Node &subtree) {
    if (uploadMenuAnchor) {
        const auto containsAnchor = [&](auto &&self, const Node &node) -> bool {
            if (&node == uploadMenuAnchor)
                return true;
            for (const auto &child : node.children())
                if (self(self, *child))
                    return true;
            return false;
        };
        if (containsAnchor(containsAnchor, subtree))
            closeUploadMenu();
    }
    if (!dispatcher)
        return;
    auto *area = dispatcher->capturedArea();
    if (!area)
        area = dispatcher->pendingTouchPressArea();
    if (withinNode(area, &subtree))
        retirePointerCapture();
}
void Ui::Impl::retireHiddenPointerCapture() {
    if (!dispatcher)
        return;
    auto *captured = dispatcher->capturedArea();
    if (!captured || visibleWithinNode(captured, scene.get()))
        return;
    retirePointerCapture();
}
void Ui::Impl::retirePanel(Node &panel, InputArea *replacement, bool hidden) {
    if (!dispatcher)
        return;
    const bool refocus = hidden && withinNode(dispatcher->focusedArea(), &panel);
    const bool touchOwned = (touchPanel == TouchPanel::Navigation && &panel == sidebar) ||
                            (touchPanel == TouchPanel::People && &panel == people);
    if (touchOwned || pressedWithin(panel) ||
        (touchPanel == TouchPanel::None && !dispatcher->pointerCaptured() &&
         withinNode(dispatcher->hoveredArea(), &panel))) {
        retirePointerCapture();
    }
    if (refocus)
        dispatcher->setFocus(replacement);
}
void Ui::Impl::composerEdited(std::uint64_t paneId) {
    if (const auto view = views.find(paneId); view != views.end())
        view->second->transcript->clearTextSelection();
}
bool Ui::Impl::transcriptOwnsFocus() const {
    const auto view = views.find(workspace.focused);
    if (!dispatcher || view == views.end())
        return false;
    for (Node *node = dispatcher->focusedArea(); node; node = node->parent())
        if (node == view->second->transcript)
            return true;
    return false;
}
bool Ui::Impl::messageCommand(std::string_view command) {
    const bool previous = command == "message-prev", next = command == "message-next";
    const bool reply = command == "message-reply" || command.starts_with("message-reply:");
    const bool react = command == "message-react" || command.starts_with("message-react:");
    if (!previous && !next && !reply && !react)
        return false;
    if (jumpOpen || paletteOpen || dialogs->active() || pickerOpen()) {
        model.status = "Close the current dialog before selecting a message";
        return true;
    }
    if (editors.composing()) {
        model.status = "Finish composition before using message actions";
        return true;
    }
    std::optional<TranscriptMessageTarget> target;
    if (command.starts_with("message-reply:") || command.starts_with("message-react:")) {
        const auto split = command.find('\n', 14);
        if (split == std::string_view::npos) {
            model.status = "Message is no longer available";
            return true;
        }
        TranscriptMessageTarget bound{};
        bound.buffer = command.substr(14, split - 14);
        const auto identity = command.substr(split + 1);
        const auto [end, error] =
            std::from_chars(identity.data(), identity.data() + identity.size(), bound.identity);
        if (error != std::errc{} || end != identity.data() + identity.size() || !bound.identity ||
            !model.buffers.contains(bound.buffer)) {
            model.status = "Message is no longer available";
            return true;
        }
        const auto pane = workspace.open(bound.buffer);
        focus(pane, false);
        syncViews();
        const auto source = views.find(pane);
        if (source != views.end())
            target = source->second->transcript->resolveMessage(bound);
        if (!target) {
            model.status = "Message is no longer available";
            return true;
        }
    }
    const auto source = views.find(workspace.focused);
    if (source == views.end() || !source->second->visible() ||
        !source->second->transcript->visible()) {
        model.status = "No conversation is available";
        return true;
    }
    auto &view = *source->second;
    if (previous || next) {
        if (!view.transcript->navigateMessage(previous ? -1 : 1)) {
            focus(view.pane.id);
            editors.sync();
        }
        return true;
    }
    if (!target) {
        target = view.transcript->selectedMessage();
    }
    if (!target) {
        model.status = transcriptOwnsFocus() ? "Selected message is no longer available"
                                             : "Select a message with C-p first";
        return true;
    }
    if (reply) {
        if (!view.transcript->replyToMessage(*target))
            model.status = "This message is no longer available for reply";
    } else if (!target->canReact)
        model.status = "The server does not support reactions to this message";
    else
        showReactionPicker(std::move(*target));
    return true;
}
void Ui::Impl::showPicker(std::string_view title, emoji::Picker::Search search) {
    if (jumpRestorePending)
        completeJumpRestore();
    else {
        jumpHadFocus = dispatcher && dispatcher->focusedArea();
        jumpWasComposerInput = dispatcher && editors.ownsFocus(dispatcher->focusedArea());
        jumpFocus =
            dispatcher ? dispatcher->captureTabFocus() : InputDispatcher::TabFocusSnapshot{};
    }
    if (!picker) {
        picker = static_cast<emoji::Picker *>(
            scene->addChild(std::make_unique<emoji::Picker>(editors.emojiCatalog())));
        if (dispatcher)
            picker->setInputDispatcher(*dispatcher);
    }
    pickerActivationKey = 0;
    retirePointerCapture();
    for (auto &[id, pane] : workspace.panes)
        pane.focusComposer = false;
    picker->sync(width, height, scale, motionEnabled());
    picker->show(title, {}, [this](std::string glyph) { finishPicker(std::move(glyph)); },
                 [this] { finishPicker(); }, std::move(search));
}
void Ui::Impl::showReactionPicker(TranscriptMessageTarget target) {
    reactionTarget = std::move(target);
    showPicker("React to " + reactionTarget->nick);
}
PaneState *Ui::Impl::textInsertionPane(std::uint64_t id, const std::string &buffer) {
    if (id != workspace.focused || buffer != model.activeBuffer || !model.buffers.contains(buffer))
        return nullptr;
    const auto pane = workspace.panes.find(id);
    const auto view = views.find(id);
    if (pane == workspace.panes.end() || pane->second.buffer != buffer || view == views.end() ||
        !visibleWithinNode(view->second->composer, scene.get()))
        return nullptr;
    return &pane->second;
}
void Ui::Impl::showInsertText(std::uint64_t id, const std::string &buffer) {
    if (!statusControlsAvailable())
        return;
    auto *input = nativeInputFor(dispatcher ? dispatcher->focusedArea() : nullptr);
    if (input && input->composing())
        return;
    auto *pane = textInsertionPane(id, buffer);
    auto insert = pane ? editors.beginTextInsertion(*pane) : std::function<bool(std::string_view)>{};
    if (!insert) {
        model.status = "No writable draft is ready for text insertion";
        return;
    }
    textInsertion.emplace(TextInsertion{id, buffer, std::move(insert)});
    if (scene->popupContext())
        scene->popupContext()->closeSelectDropdown();
    showPicker("Insert text", [this](std::string_view query) -> emoji::Picker::SearchResults {
        if (query.find_first_not_of(" \t\n\r\f\v") == query.npos) {
            const auto recent = symbolCatalog.recents(model.settings.recentInsertText);
            if (!recent.empty())
                return {recent, "Recently used"};
        }
        return {symbolCatalog.matches(query), {}};
    });
}
void Ui::Impl::validateTextInsertion() {
    if (!textInsertion)
        return;
    if (dialogs->active() || media->modalActive() || topicSource ||
        uploadStage != UploadStage::Closed)
        finishPicker({}, false);
    else if (!textInsertionPane(textInsertion->pane, textInsertion->buffer)) {
        model.status = "The original draft is no longer available";
        finishPicker({}, false);
    }
}
void Ui::Impl::finishPicker(std::string glyph, bool restoreFocus) {
    if (!pickerOpen())
        return;
    auto target = std::exchange(reactionTarget, std::nullopt);
    auto insertion = std::exchange(textInsertion, std::nullopt);
    pickerActivationKey = 0;
    retireSubtreePointerCapture(*picker);
    picker->hide();
    if (!glyph.empty() && target) {
        const auto source = views.find(workspace.focused);
        if (source == views.end() || source->second->pane.buffer != target->buffer ||
            !source->second->transcript->reactToMessage(*target, std::move(glyph)))
            model.status = "Message or reaction capability is no longer available";
    } else if (!glyph.empty() && insertion) {
        if (!statusControlsAvailable() || !textInsertionPane(insertion->pane, insertion->buffer)) {
            model.status = "The original draft is no longer available";
            return;
        }
        if (insertion->insert(glyph)) {
            auto key = symbols::recentKey(glyph);
            if (!key.empty())
                queue(model, "remember-insert-text", {}, std::move(key));
            jumpFocus = {.index = std::nullopt,
                         .key = "composer:" + std::to_string(insertion->pane) + ":input",
                         .fallbackKey = std::nullopt};
            jumpHadFocus = jumpWasComposerInput = true;
        } else
            model.status = "The draft changed before text could be inserted";
    }
    // Reuse the existing single bounded native-return slot; no modal stack or event replay.
    if (restoreFocus) {
        jumpRestorePending = true;
        jumpRestoreAfterLayout = false;
        restoreJumpFocus(false);
    }
}
void Ui::Impl::beforeBufferRename(std::string_view oldId, std::string_view newId) {
    dismissTopic();
    editors.prepareBufferRename(oldId, newId);
    for (const auto &[id, view] : views)
        if (view->pane.buffer == oldId || view->pane.buffer == newId)
            view->transcript->beforeBufferRename(oldId, newId);
}

void Ui::Impl::remapBuffer(std::string_view oldId, std::string_view newId) {
    if (scene->popupContext())
        scene->popupContext()->closeSelectDropdown();
    editors.remapBuffer(oldId, newId, workspace.focused);
    if (chatSummary && chatSummary->buffer == oldId)
        chatSummary->buffer = newId;
    if (summaryReadySource == oldId)
        summaryReadySource = newId;
    for (const auto &[id, view] : views)
        view->transcript->remapBuffer(oldId, newId);
    std::uint64_t oldPane = 0, newPane = 0;
    if ((jumpOpen || jumpRestorePending || paletteOpen || pickerOpen() || dialogs->active()) &&
        oldId != newId)
        for (const auto &[id, pane] : workspace.panes) {
            if (pane.buffer == oldId)
                oldPane = id;
            if (pane.buffer == newId)
                newPane = id;
        }
    workspace.remapBuffer(oldId, newId);
    if (oldPane && newPane && oldPane != newPane) {
        const auto survivor = workspace.panes.contains(oldPane) ? oldPane : newPane;
        const auto removed = survivor == oldPane ? newPane : oldPane;
        for (auto *snapshot : {&jumpFocus, &paletteFocus})
            for (auto *key : {&snapshot->key, &snapshot->fallbackKey})
                if (key->has_value())
                    ui_logic::remapPaneFocusKey(key->value(), removed, survivor);
        dialogs->remapPane(removed, survivor);
    }
    pruneViews();
    dialogs->remapBuffer(oldId, newId);
    people->remapBuffer(oldId, newId);
    sidebar->remapBuffer(oldId, newId);
    for (auto *snapshot : {&jumpFocus, &paletteFocus})
        for (auto *key : {&snapshot->key, &snapshot->fallbackKey})
            if (key->has_value() && !key->value().empty())
                ui_logic::remapBufferFocusKey(key->value(), oldId, newId);
    for (auto *target : {&reactionTarget, &paletteMessageTarget})
        if (*target && (*target)->buffer == oldId)
            (*target)->buffer = newId;
    if (textInsertion && oldId != newId &&
        (textInsertion->buffer == oldId || textInsertion->buffer == newId)) {
        model.status = "The original draft is no longer available";
        finishPicker();
    }
    if (jumpOpen) {
        jump->remap(oldId, newId);
        updateJumpCandidates();
    }
    if (oldId != newId) {
        if (lastBuffer == oldId)
            lastBuffer = newId;
        if (publishedActive == oldId)
            publishedActive = newId;
        for (auto &command : pending) {
            const size_t start = command.starts_with("buffer:")           ? 7
                                 : command.starts_with("nick:")           ? 5
                                 : command.starts_with("nick-action:")    ? 12
                                 : command.starts_with("insert-nick:")    ? 12
                                 : command.starts_with("buffer-command:") ? 15
                                 : command.starts_with("message-react:")  ? 14
                                 : command.starts_with("message-reply:")  ? 14
                                                                          : 0;
            if (!start)
                continue;
            const auto end = start == 7 ? command.size() : command.find('\n', start);
            if (end != std::string::npos &&
                std::string_view(command).substr(start, end - start) == oldId)
                command.replace(start, end - start, newId);
        }
    }
    for (auto &[server, buffer] : lastServerBuffer)
        if (buffer == oldId) {
            buffer = newId;
            shellDirty = true;
        }
    if (paletteOpen && paletteTracksBuffers) {
        if (selected < matches.size() && matches[selected].kind == PaletteKind::Buffer &&
            matches[selected].id == oldId)
            matches[selected].id = newId;
        rebuildMatches(true);
    }
    for (const auto &[id, view] : views)
        if (view->pane.buffer == newId)
            view->titleLine->sync(view->pane, workspace.focused == id, scale, peopleRegularMode,
                                  navigationMode);
    // This callback runs inside core reduction, including the final shutdown
    // tick. Publish live identities before core can perform any same-tick save.
    observeLocalResets();
    workspace.persist();
    persistShell();
}

void Ui::Impl::createUploadPanel() {
    uploadPanel = static_cast<UploadSheet *>(scene->addChild(std::make_unique<UploadSheet>()));
    uploadPanel->setZIndex(1050);
    uploadPanel->setDialogStyle();
    uploadPanel->setVisible(false);
    uploadPanel->setClipChildren(true);
    auto *scroll = static_cast<ScrollView *>(uploadPanel->addChild(std::make_unique<ScrollView>()));
    uploadPanel->scroll = scroll;
    scroll->setViewportPaddingH(0);
    scroll->setViewportPaddingV(0);
    scroll->setReserveScrollbarGutter(true);
    scroll->content()->setDirection(FlexDirection::Vertical);
    scroll->content()->setAlign(FlexAlign::Stretch);
    auto content = ui::column({.align = FlexAlign::Stretch, .fillWidth = true});
    auto heading = ui::column({.align = FlexAlign::Stretch, .gap = 2},
                              ui::label({.out = &uploadTitle, .maxLines = 0}),
                              ui::label({.out = &uploadContext, .maxLines = 0}));
    content->addChild(std::move(heading));
    content->addChild(ui::label({.out = &uploadNotice, .maxLines = 0}));
    content->addChild(ui::label({.out = &uploadResult, .maxLines = 2}));
    auto summary = ui::column({.align = FlexAlign::Stretch, .gap = 2},
                              ui::label({.out = &uploadItem, .maxLines = 2}),
                              ui::label({.out = &uploadDetail, .maxLines = 0}));
    uploadSummary = summary.get();
    content->addChild(std::move(summary));
    uploadContent = content.get();
    uploadText = static_cast<Input *>(content->addChild(std::make_unique<Input>()));
    uploadText->inputArea()->setTabFocusKey("upload-text");
    uploadText->setMultiline(true);
    uploadPanel->editor = uploadText;
    uploadText->setPlaceholder("Type or paste text…");
    uploadText->setVisible(false);
    uploadText->setOnChange([this](const std::string &) {
        if (uploadStage == UploadStage::Preparing && uploadMime == "text/plain")
            uploadDraftChanged = true;
        if ((uploadStage == UploadStage::Review || uploadStage == UploadStage::Error) &&
            uploadMime == "text/plain" && !uploadFile.path.empty()) {
            uploadStage = UploadStage::Editing;
            uploadFile = {};
            uploadFileIdentity.reset();
            privateUpload = {};
            uploadPreview->reset();
            uploadMessage = "Text changed; review again before uploading";
        }
    });
    uploadPreview =
        static_cast<UploadPreview *>(content->addChild(std::make_unique<UploadPreview>()));
    uploadPanel->preview = uploadPreview;
    uploadPreview->setHitTestVisible(false);
    uploadPreview->setVisible(false);
    auto host = ui::column({.align = FlexAlign::Stretch},
                           ui::label({.out = &uploadHostTitle, .maxLines = 0}),
                           ui::label({.out = &uploadHostAddress, .maxLines = 0}));
    uploadHost = host.get();
    auto hostActions = ui::row({.fillWidth = true});
    uploadHostActions = hostActions.get();
    hostActions->setWrap(true);
    auto actions = ui::row({.justify = FlexJustify::End, .fillWidth = true});
    uploadActions = actions.get();
    actions->setWrap(true);
    static constexpr std::array<std::string_view, 8> commands = {
        "upload-start",       "upload-insert",  "upload-copy", "upload-close",
        "upload-review-text", "upload-default", "upload-host", "upload-reduce"};
    for (const std::size_t i : {6u, 5u, 3u, 2u, 1u, 7u, 4u, 0u}) {
        auto button = std::make_unique<Button>();
        button->setVariant(i == 0 || i == 1 || i == 4 ? ButtonVariant::Primary
                           : i == 2 || i == 6         ? ButtonVariant::Outline
                                                      : ButtonVariant::Ghost);
        button->setOpaqueSurface(true);
        button->setTabStop(true);
        button->inputArea()->setTabFocusKey(std::string(commands[i]));
        button->inputArea()->setFocusOnPointerPress(false);
        button->setOnClick([this, command = std::string(commands[i]), i] {
            pending.push_back(i == 0 && privateUpload.requiresOriginalConsent ? "upload-original"
                                                                              : command);
        });
        auto &row = i == 5 || i == 6 ? *hostActions : *actions;
        uploadButtons[i] = static_cast<Button *>(row.addChild(std::move(button)));
    }
    host->addChild(std::move(hostActions));
    host->addChild(ui::label({.out = &uploadVisibility, .maxLines = 0}));
    host->addChild(ui::label({.out = &uploadCredentials, .maxLines = 0}));
    content->addChild(std::move(host));
    content->addChild(std::move(actions));
    scroll->content()->addChild(std::move(content));
}

void Ui::Impl::showUploadMenu(std::uint64_t pane, const std::string &buffer, Node &anchor,
                              std::optional<InputArea::PointerData> pointer) {
    if (uploadStage != UploadStage::Closed) {
        model.status = "Finish or close the current upload first";
        return;
    }
    auto origin = editors.captureUploadOrigin(pane);
    const auto source = model.buffers.find(buffer);
    if (!origin || source == model.buffers.end() || !anchor.popupContext())
        return;
    if (usesNetworkProxy(model, source->second.server)) {
        model.status = "Uploads are disabled for proxied networks.";
        return;
    }
    uploadOrigin = *origin;
    uploadSource = source->second.server;
    uploadSourceTarget = source->second.kind == "server" ? "Server log" : source->second.target;
    uploadConfig = model.settings.uploads;
    uploadAuthorizationRevoked = false;
    uploadSoju = sojuFileHostContext(model, uploadSource);
    const auto generation = ++uploadMenuGeneration;
    uploadMenuAnchor = &anchor;
    uploadMenuPane = pane;
    uploadMenuDismissed = false;
    if (uploadSourceKind == UploadSource::Image) {
        beginUploadSource();
        return;
    }
    std::vector<ContextMenuEntry> sources;
    constexpr std::array<std::string_view, 3> icons{"file", "file-text", "clipboard"};
    for (const auto &[value, label] : std::array<std::pair<std::size_t, const char *>, 3>{
             {{0, "File…"}, {1, "Text / paste…"}, {2, "Clipboard…"}}}) {
        ContextMenuEntry entry{};
        entry.value = value;
        entry.label = label;
        entry.icon = icons[value];
        entry.enabled = value != 2 || payloadClipboard;
        sources.push_back(std::move(entry));
    }
    float x = 0, y = 0;
    Node::absolutePosition(&anchor, x, y);
    SelectPopupContext::DropdownRequest request{};
    request.anchorX = static_cast<std::int32_t>(x);
    request.anchorY = static_cast<std::int32_t>(y);
    request.anchorWidth = static_cast<std::int32_t>(std::max(1.f, anchor.width()));
    request.anchorHeight = static_cast<std::int32_t>(std::max(1.f, anchor.height()));
    request.inputSerial = pointer ? pointer->serial : 0;
    request.menuWidth = 250 * scale;
    request.fontSize = 14 * scale;
    request.font = themeUiFont();
    request.menu = std::move(sources);
    SelectPopupContext::DropdownCallbacks callbacks{};
    callbacks.onSelect = [this, generation](std::size_t value) {
        if (generation != uploadMenuGeneration || !uploadMenuCurrent() || value > 2)
            return;
        uploadSourceKind = static_cast<UploadSource>(value);
        beginUploadSource();
    };
    callbacks.onDismiss = [this, generation] {
        if (generation == uploadMenuGeneration)
            uploadMenuDismissed = true;
    };
    anchor.popupContext()->openSelectDropdown(request, std::move(callbacks));
}

void Ui::Impl::showUploadHosts() {
    if (!uploadMenuCurrent())
        return;
    auto &anchor = *uploadMenuAnchor;
    const auto generation = ++uploadMenuGeneration;
    uploadMenuDismissed = false;
    std::vector<ContextMenuEntry> entries;
    static constexpr std::array<std::string_view, 10> providerIcons = {
        "clipboard", "upload", "cloud", "clock", "cat", "network", "link", "server", "server",
        "server"};
    for (std::size_t index = 0; index < providerIcons.size(); ++index) {
        const auto provider = static_cast<UploadProvider>(index);
        ContextMenuEntry entry{};
        entry.value = static_cast<std::size_t>(provider);
        entry.label = std::string(uploadProviderLabel(provider));
        entry.icon = providerIcons[static_cast<std::size_t>(provider)];
        entry.radio = true;
        entry.toggleState = provider == uploadConfig.provider ? 1 : 0;
        if (provider == UploadProvider::Soju)
            entry.enabled = uploadSojuAvailable();
        else if (provider == UploadProvider::Custom)
            entry.enabled = !tokenUploadProvider(model.settings.uploads.provider) &&
                            safeUploadUrl(model.settings.uploads.customEndpoint) &&
                            !model.settings.uploads.customEndpoint.contains('#');
        else if (tokenUploadProvider(provider))
            entry.enabled = model.settings.uploads.provider == provider &&
                            !uploadEndpoint(model.settings.uploads).empty();
        if (!entry.enabled)
            entry.label += provider == UploadProvider::Soju ? " — unavailable for this source"
                                                            : " — configure in Settings";
        entries.push_back(std::move(entry));
    }
    ContextMenuEntry settings{};
    settings.value = providerIcons.size();
    settings.label = "Web host settings…";
    settings.icon = "settings";
    entries.push_back(std::move(settings));
    float x = 0, y = 0;
    Node::absolutePosition(&anchor, x, y);
    SelectPopupContext::DropdownRequest request{};
    request.anchorX = static_cast<std::int32_t>(x);
    request.anchorY = static_cast<std::int32_t>(y);
    request.anchorWidth = static_cast<std::int32_t>(std::max(1.f, anchor.width()));
    request.anchorHeight = static_cast<std::int32_t>(std::max(1.f, anchor.height()));
    request.inputSerial = 0;
    request.menuWidth = 300 * scale;
    request.maxMenuWidth = 440 * scale;
    request.fontSize = 14 * scale;
    request.font = themeUiFont();
    request.maxVisibleOptions = 11;
    request.selectedIndex = static_cast<std::size_t>(uploadConfig.provider);
    request.menu = std::move(entries);
    SelectPopupContext::DropdownCallbacks callbacks{};
    callbacks.onSelect = [this, generation](std::size_t value) {
        if (generation == uploadMenuGeneration)
            selectUploadHost(value);
    };
    callbacks.onDismiss = [this, generation] {
        if (generation == uploadMenuGeneration)
            uploadMenuDismissed = true;
    };
    anchor.popupContext()->openSelectDropdown(request, std::move(callbacks));
}
void Ui::Impl::selectUploadHost(std::size_t value) {
    const bool existing = uploadStage != UploadStage::Closed;
    if ((existing && uploadStage != UploadStage::Editing && uploadStage != UploadStage::Review &&
         uploadStage != UploadStage::Error) ||
        (!existing && !uploadMenuCurrent()))
        return;
    ++uploadMenuGeneration;
    uploadMenuAnchor = nullptr;
    if (value == static_cast<std::size_t>(UploadProvider::Chibisafe) + 1) {
        pending.push_back("settings-uploads");
        return;
    }
    if (value > static_cast<std::size_t>(UploadProvider::Chibisafe))
        return;
    auto next = model.settings.uploads;
    next.provider = static_cast<UploadProvider>(value);
    next.maxBytes = std::min(next.maxBytes, uploadProviderLimit(next.provider));
    const auto configured = model.settings.uploads.provider;
    if ((tokenUploadProvider(next.provider) && next.provider != configured) ||
        (next.provider == UploadProvider::Custom && tokenUploadProvider(configured)))
        return;
    if (next.provider != UploadProvider::Custom && !tokenUploadProvider(next.provider)) {
        next.username.clear();
        next.password.clear();
        next.passwordRef.clear();
    }
    std::string authority;
    if (next.provider != UploadProvider::Soju)
        authority = uploadAuthority(uploadEndpoint(next));
    else if (uploadSojuAvailable())
        authority = uploadAuthority(uploadSoju->endpoint);
    if (authority.empty() || !validateUploadConfig(next).empty()) {
        uploadMessage = existing
                            ? "That file host is unavailable. Choose a different host."
                            : "That file host is unavailable. Close and reopen the attachment.";
        if (!existing)
            uploadStage = UploadStage::Error;
        return;
    }
    uploadConfig = std::move(next);
    uploadHostAuthority = std::move(authority);
    if (existing) {
        uploadMessage.clear();
        if (!uploadFile.path.empty()) {
            uploadStage = UploadStage::Review;
            if (uploadFile.size > uploadConfig.maxBytes) {
                uploadStage = UploadStage::Error;
                uploadMessage = "This host accepts up to " +
                                transferByteCount(uploadConfig.maxBytes) +
                                ". Choose a different host or a smaller file.";
            }
        }
        return;
    }
    uploadFile = {};
    uploadFileIdentity.reset();
    uploadPreview->reset();
    uploadUrl.clear();
    uploadMessage.clear();
    uploadProgress = {};
    if (uploadSourceKind == UploadSource::File) {
        if (filePicker.open())
            uploadStage = UploadStage::Choosing;
        else {
            uploadStage = UploadStage::Error;
            uploadMessage = "The native file chooser could not be opened";
        }
    } else if (uploadSourceKind == UploadSource::Text) {
        uploadText->setValue("");
        uploadStage = UploadStage::Editing;
        uploadFocusRequested = true;
    } else if (uploadSourceKind == UploadSource::Image) {
        prepareUploadBytes();
    } else if (payloadClipboard) {
        uploadStage = UploadStage::Reading;
        const auto requestGeneration = uploadMenuGeneration;
        const std::weak_ptr<int> token = uploadAlive;
        uploadPayloadRequest = payloadClipboard->requestPayload(
            uploadConfig.maxBytes, [this, token, requestGeneration](Clipboard::Payload payload) {
                if (token.expired())
                    return;
                if (requestGeneration != uploadMenuGeneration ||
                    uploadStage != UploadStage::Reading)
                    return;
                uploadPayloadRequest = 0;
                if (payload.status != Clipboard::PayloadStatus::Success) {
                    uploadStage = UploadStage::Error;
                    uploadMessage = "Clipboard unavailable, changed, or larger than the host limit";
                    return;
                }
                uploadMime = std::move(payload.mime);
                uploadBytes = std::move(payload.bytes);
                if (!uploadMime.starts_with("image/")) {
                    uploadText->setValue(uploadBytes);
                    uploadBytes.clear();
                    uploadStage = UploadStage::Editing;
                    uploadFocusRequested = true;
                } else
                    prepareUploadBytes();
            });
    }
}

void Ui::Impl::beginUploadSource() {
    if (!uploadMenuCurrent())
        return;
    const bool available = uploadConfig.provider == UploadProvider::Soju
                               ? uploadSojuAvailable()
                               : safeUploadUrl(uploadEndpoint(uploadConfig)) &&
                                     validateUploadConfig(uploadConfig).empty();
    if (!available || !uploadTrustCurrent()) {
        showUploadHosts();
        return;
    }
    selectUploadHost(static_cast<std::size_t>(uploadConfig.provider));
}

void Ui::Impl::prepareUploadBytes() {
    const bool editing = uploadStage == UploadStage::Editing;
    if (uploadBytes.empty() || (editing && uploadBytes.size() > uploadConfig.maxBytes)) {
        uploadBytes.clear();
        uploadStage = editing ? UploadStage::Editing : UploadStage::Error;
        uploadMessage = "The source is empty or exceeds the host limit.";
        return;
    }
    UploadPreparation request;
    request.bytes = std::move(uploadBytes);
    request.mime = uploadMime;
    if (uploader.prepare(std::move(request))) {
        uploadStage = UploadStage::Preparing;
        uploadDraftChanged = false;
        uploadCancelRequested = false;
        uploadMessage.clear();
    }
}

void Ui::Impl::uploadAction(std::string_view action) {
    if (action == "upload-reduce" &&
        (uploadStage == UploadStage::Review || uploadStage == UploadStage::Error) &&
        privateUpload.canReduce && uploadFileIdentity && uploadTrustCurrent()) {
        UploadPreparation request;
        request.path = uploadFile.path;
        request.mime = uploadFile.mime;
        request.identity = uploadFileIdentity;
        request.reduce = true;
        if (uploader.prepare(std::move(request))) {
            uploadStage = UploadStage::Preparing;
            uploadCancelRequested = false;
            uploadMessage.clear();
        }
        return;
    }
    if (action == "upload-host" &&
        (uploadStage == UploadStage::Editing || uploadStage == UploadStage::Review ||
         uploadStage == UploadStage::Error)) {
        if (uploadText->composing()) {
            uploadMessage = "Finish input-method composition before changing host";
            return;
        }
        uploadMenuAnchor = uploadButtons[6];
        showUploadHosts();
        return;
    }
    if (action == "upload-default" && uploadTrustCurrent() && uploadStage != UploadStage::Closed &&
        uploadStage != UploadStage::Uploading) {
        if (tokenUploadProvider(model.settings.uploads.provider) &&
            model.settings.uploads.provider != uploadConfig.provider) {
            model.settings.uploads.customEndpoint = UploadConfig{}.customEndpoint;
            model.settings.uploads.username.clear();
            model.settings.uploads.password.clear();
            model.settings.uploads.passwordRef.clear();
        }
        model.settings.uploads.provider = uploadConfig.provider;
        model.settings.uploads.maxBytes =
            std::min(model.settings.uploads.maxBytes, uploadProviderLimit(uploadConfig.provider));
        queue(model, "save");
        uploadMessage = "Host made default";
        return;
    }
    if (action == "upload-review-text" && uploadStage == UploadStage::Editing) {
        if (uploadText->composing()) {
            uploadMessage = "Finish input-method composition before reviewing";
            return;
        }
        uploadBytes = uploadText->value();
        uploadMime = "text/plain";
        prepareUploadBytes();
        return;
    }
    if (action == "upload-close") {
        if (uploadStage == UploadStage::Uploading) {
            uploadCredentialWorker.request_stop();
            uploader.cancel();
            uploadCancelRequested = true;
            uploadMessage = "Cancelling upload…";
        } else if (uploadStage == UploadStage::Choosing) {
            filePicker.cancel();
            uploadMessage = "Closing file chooser…";
        } else if (uploadStage == UploadStage::Preparing) {
            uploader.cancel();
            uploadCancelRequested = true;
            uploadMessage = "Cancelling preparation…";
        } else {
            retireSubtreePointerCapture(*uploadPanel);
            ++uploadMenuGeneration;
            if (payloadClipboard && uploadPayloadRequest)
                payloadClipboard->cancelPayload(uploadPayloadRequest);
            uploadPayloadRequest = 0;
            privateUpload = {};
            uploadFile = {};
            uploadFileIdentity.reset();
            uploadPreview->reset();
            uploadBytes.clear();
            uploadMime.clear();
            uploadText->setValue("");
            uploadSourceKind = UploadSource::File;
            uploadStage = UploadStage::Closed;
            uploadFocusRequested = false;
            uploadUrl.clear();
            uploadHostAuthority.clear();
            uploadSoju.reset();
            uploadConfig.password.clear();
            uploadConfig.passwordRef.clear();
        }
        return;
    }
    if (action == "upload-copy" && uploadStage == UploadStage::Complete) {
        clipboard.setClipboardText(uploadUrl);
        uploadMessage = "Link copied";
    } else if (action == "upload-insert" && uploadStage == UploadStage::Complete) {
        if (editors.insertUpload(uploadOrigin, uploadUrl, true) ==
            EditorStore::UploadInsertResult::Inserted) {
            uploadAction("upload-close");
        } else {
            uploadMessage = "Finish composition and collapse selection in the original draft, or "
                            "Copy the retained link";
        }
    } else if (action == (privateUpload.requiresOriginalConsent ? "upload-original" : "upload-start") &&
               (uploadStage == UploadStage::Review || uploadStage == UploadStage::Error) &&
               !uploadFile.path.empty() && uploadFile.size <= uploadConfig.maxBytes &&
               !uploadHostAuthority.empty()) {
        if (uploadMime == "text/plain" && uploadText->composing()) {
            uploadMessage = "Finish input-method composition before uploading reviewed text";
            return;
        }
        if (!uploadTrustCurrent()) {
            uploadAuthorizationRevoked = true;
            uploadStage = UploadStage::Error;
            uploadMessage = "Host authorization or source session changed. Close and start again.";
            return;
        }
        if (!uploadFileIdentity || inspectUploadFile(uploadFile.path) != uploadFileIdentity) {
            uploadStage = UploadStage::Error;
            uploadFileIdentity.reset();
            uploadPreview->reset();
            uploadMessage = "The reviewed file changed; close and choose it again";
            return;
        }
        UploadRequest request;
        request.config = uploadConfig;
        request.path = uploadFile.path;
        request.filename = privateUpload.filename;
        request.mime = uploadFile.mime;
        request.reviewedFile = uploadFileIdentity;
        if (uploadConfig.provider == UploadProvider::Soju) {
            request.endpoint = uploadSoju->endpoint;
            request.config.username = uploadSoju->account;
            request.config.password = uploadSoju->password;
            request.config.passwordRef = uploadSoju->passwordRef;
            request.credentialHost = uploadSoju->physicalHost;
            request.trustedFileHost = uploadSoju->trustedHost;
        } else if (!Storage::hasUploadPassword(uploadConfig)) {
            request.config.password.clear();
            request.config.passwordRef.clear();
        } else if (!model.credentialMigrationError.empty() && !uploadConfig.password.empty()) {
            uploadStage = UploadStage::Error;
            uploadMessage = model.credentialMigrationError;
            return;
        }
        try {
            if (!request.config.passwordRef.empty()) {
                std::packaged_task<UploadRequest(std::stop_token)> resolve(
                    [request = std::move(request)](std::stop_token stop) mutable {
                        auto &config = request.config;
                        config.password = config.provider == UploadProvider::Soju
                                              ? Storage::identityPassword(
                                                    config.password, config.passwordRef, stop)
                                              : Storage::uploadPassword(config, stop);
                        config.passwordRef.clear();
                        return std::move(request);
                    });
                auto result = resolve.get_future();
                uploadCredentialWorker = std::jthread(std::move(resolve));
                uploadCredentialResult = std::move(result);
            } else if (!uploader.start(std::move(request))) {
                return;
            }
        } catch (const std::exception &error) {
            uploadStage = UploadStage::Error;
            uploadMessage = error.what();
            return;
        }
        uploadStage = UploadStage::Uploading;
        uploadPanel->scroll->requestScrollToOffset(0);
        uploadCancelRequested = false;
        uploadMessage = uploadCredentialResult.valid() ? "Resolving the saved password…" : "";
        uploadProgress = {};
    }
}

void Ui::Impl::pollUpload() {
    if (auto result = filePicker.poll()) {
        if (uploadStage == UploadStage::Choosing) {
            if (result->status == platform::FilePickerStatus::Cancelled) {
                uploadStage = UploadStage::Error;
                uploadAction("upload-close");
            } else if (result->status == platform::FilePickerStatus::Error) {
                uploadStage = UploadStage::Error;
                uploadMessage = result->error;
            } else {
                auto &file = result->file;
                UploadPreparation request;
                request.path = std::move(file.path);
                request.mime = std::move(file.mime);
                request.filename = std::move(file.name);
                request.identity = file.identity;
                if (uploader.prepare(std::move(request))) {
                    uploadStage = UploadStage::Preparing;
                    uploadCancelRequested = false;
                    uploadMessage.clear();
                }
            }
        }
    }
    if (auto prepared = uploader.takePreparation(); prepared && uploadStage == UploadStage::Preparing) {
        if (uploadCancelRequested) {
            uploadStage = UploadStage::Error;
            uploadAction("upload-close");
        } else if (uploadTrustCurrent()) {
            if (uploadMime == "text/plain" && uploadDraftChanged) {
                uploadStage = UploadStage::Editing;
                uploadMessage = "Text changed; review again before uploading";
                return;
            }
            uploadStage = UploadStage::Review;
            if (prepared->identity) {
                privateUpload = std::move(*prepared);
                uploadFile.path = privateUpload.path;
                uploadFile.name = privateUpload.filename;
                uploadFile.mime = privateUpload.mime;
                uploadFile.identity = *privateUpload.identity;
                uploadFile.size = privateUpload.identity->size;
                uploadFileIdentity = privateUpload.identity;
                if (uploadFile.mime.starts_with("image/"))
                    uploadPreview->reset(uploadFile.path, uploadFileIdentity);
                else
                    uploadPreview->reset();
                uploadMessage.clear();
            } else {
                uploadMessage = std::move(prepared->error);
                if (!uploadFileIdentity)
                    uploadStage = uploadMime == "text/plain" ? UploadStage::Editing : UploadStage::Error;
            }
            if (uploadFileIdentity && uploadFile.size > uploadConfig.maxBytes) {
                uploadStage = UploadStage::Error;
                if (!uploadMessage.empty())
                    uploadMessage += "\n";
                uploadMessage += "This host accepts up to " +
                                 transferByteCount(uploadConfig.maxBytes) +
                                 ". Reduce image size if available, or choose another host.";
            }
        } else {
            uploadAuthorizationRevoked = true;
            uploadStage = UploadStage::Error;
            uploadMessage = "Host authorization or source session changed. Close and start again.";
        }
    }
    if (auto progress = uploader.takeProgress())
        uploadProgress = *progress;
    if (uploadStage == UploadStage::Uploading && !uploadTrustCurrent()) {
        uploadCredentialWorker.request_stop();
        uploader.cancel();
        uploadCancelRequested = true;
        uploadAuthorizationRevoked = true;
        uploadMessage = "Host authorization or source session changed; cancelling upload";
    }
    if ((uploadStage == UploadStage::Review || uploadStage == UploadStage::Error ||
         uploadStage == UploadStage::Choosing || uploadStage == UploadStage::Editing ||
         uploadStage == UploadStage::Reading) &&
        !uploadTrustCurrent()) {
        uploadAuthorizationRevoked = true;
        uploadMessage = "Host authorization or source session changed. Close and start again.";
        if (uploadStage != UploadStage::Choosing)
            uploadStage = UploadStage::Error;
    }
    auto result = uploader.takeResult();
    if (uploadCredentialResult.valid() &&
        uploadCredentialResult.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        // Never start the transfer with an authorization revoked during the keyring lookup.
        if (uploadCancelRequested) {
            uploadCredentialResult = {};
            result = UploadResult{UploadError::Cancelled, {}, {}};
        } else {
            try {
                auto request = uploadCredentialResult.get();
                if (uploader.start(std::move(request)))
                    uploadMessage.clear();
                else
                    result = UploadResult{UploadError::InvalidRequest, {}, "Uploader is busy."};
            } catch (const std::exception &error) {
                result = UploadResult{UploadError::InvalidRequest, {}, error.what()};
            }
        }
    }
    if (result) {
        if (!uploadOrigin.state) {
            uploadStage = UploadStage::Error;
            uploadAction("upload-close");
        } else if (*result) {
            uploadUrl = std::move(result->url);
            uploadStage = UploadStage::Complete;
            if (!uploadCancelRequested && uploadTrustCurrent() &&
                editors.insertUpload(uploadOrigin, uploadUrl) ==
                    EditorStore::UploadInsertResult::Inserted) {
                uploadAction("upload-close");
            } else {
                uploadMessage =
                    uploadCancelRequested
                        ? "The upload finished before it could be cancelled. The link was not sent."
                        : "The original draft changed or is unavailable. The link was not sent.";
            }
        } else {
            uploadStage = UploadStage::Error;
            if (inspectUploadFile(uploadFile.path) != uploadFileIdentity) {
                uploadFileIdentity.reset();
                uploadPreview->reset();
            }
            uploadMessage =
                result->error == UploadError::Cancelled ? "Upload cancelled." : result->message;
        }
    }
}

void Ui::Impl::syncUploadPanel() {
    const bool visible = uploadStage != UploadStage::Closed;
    if (visible && !uploadPanel->visible()) {
        uploadPanel->scroll->requestScrollToOffset(0);
        openPanel(*uploadPanel);
    }
    if (!visible || !motionEnabled())
        resetPanelOpacity(*uploadPanel);
    if (!visible && uploadPanel->visible())
        retireSubtreePointerCapture(*uploadPanel);
    uploadPanel->setVisible(visible);
    uploadPanel->setExcludeSubtreeFromTabOrder(!visible);
    if (!visible)
        return;
    const bool editing = uploadStage == UploadStage::Editing;
    const bool reviewing = uploadStage == UploadStage::Review;
    const bool failed = uploadStage == UploadStage::Error;
    const bool complete = uploadStage == UploadStage::Complete;
    const bool sending = uploadStage == UploadStage::Uploading;
    const bool choosing = uploadStage == UploadStage::Choosing;
    const bool reading = uploadStage == UploadStage::Reading;
    const bool preparing = uploadStage == UploadStage::Preparing;
    const bool hasFile = !uploadFile.path.empty();
    const bool textReview = uploadMime == "text/plain" && hasFile && (reviewing || failed);
    const bool showText = editing || textReview;
    if (!showText && uploadText->visible())
        retireSubtreePointerCapture(*uploadText);
    uploadText->setVisible(showText);
    uploadText->setExcludeSubtreeFromTabOrder(!showText);
    const auto &font = themeMessageFont();
    uploadText->setFontFamily(font.family);
    uploadText->setFontFeatures(font.features);
    uploadText->setFontSize(14 * scale);
    uploadText->setFontWeight(font.weight);
    uploadText->setFrameRadius(themeCornerRadius());
    uploadPreview->showForReview(reviewing || failed);

    const Color surface = themeForegroundColor("surface_container_high");
    const Color hostSurface = themeForegroundColor("surface_container_low");
    const auto label = [&](Label *node, std::string_view text, float size, Color foreground,
                           bool strong = false) {
        node->setVisible(!text.empty());
        node->setText(text);
        node->setFontFamily(font.family);
        if (node->font().features != font.features)
            node->setFontFeatures(font.features);
        node->setFontWeight(strong ? FontWeight::Bold : font.weight);
        node->setFontSize(size * scale);
        node->setColor(foreground);
    };
    const auto on = [](Color surface, const char *role) {
        return themePairedForeground(surface, themeForegroundColor(role));
    };
    const Color ink = on(surface, "on_surface");
    const Color muted = on(surface, "on_surface_variant");
    const Color hostInk = on(hostSurface, "on_surface");
    const Color hostMuted = on(hostSurface, "on_surface_variant");
    const std::string_view title = editing     ? "Prepare text"
                                   : reviewing ? "Review attachment"
                                   : choosing  ? "Choose a file"
                                   : reading   ? "Reading clipboard"
                                   : preparing ? "Preparing attachment"
                                   : sending   ? "Uploading attachment"
                                   : complete  ? "Link ready"
                                               : "Upload not completed";
    label(uploadTitle, title, 18, ink, true);
    std::string context = "Draft: " + uploadSourceTarget;
    context.append(" · ").append(serverDisplayName(model, uploadSource));
    label(uploadContext, context, 12, muted);

    std::string progress;
    if (sending && uploadProgress.total && uploadProgress.sent >= uploadProgress.total)
        progress = "Waiting for the host to confirm the upload…";
    else if (sending && uploadProgress.total && uploadProgress.sent)
        progress = transferByteCount(uploadProgress.sent) + " of " +
                   transferByteCount(uploadProgress.total) + " transferred";
    else if (sending)
        progress = "Preparing to send…";
    const std::string_view notice = !uploadMessage.empty() ? std::string_view(uploadMessage)
                                    : choosing ? "Select a file in the desktop file chooser."
                                    : reading  ? "Getting the selected text or image."
                                    : preparing ? "Preparing the bytes for your review."
                                    : editing  ? "Review your text before sending it to the host."
                                    : sending  ? std::string_view(progress)
                                               : std::string_view{};
    label(uploadNotice, notice, 13, failed ? on(surface, "error") : ink);
    label(uploadResult, complete ? std::string_view(uploadUrl) : std::string_view{}, 13,
          on(surface, "primary"));

    const bool showFile = hasFile && (reviewing || failed || sending);
    uploadSummary->setVisible(showFile);
    label(uploadItem, showFile ? std::string_view(uploadFile.name) : std::string_view{}, 14, ink,
          true);
    std::string detail;
    if (showFile && !sending) {
        detail = uploadFile.mime.empty() ? "File" : uploadFile.mime;
        detail += " · " + transferByteCount(uploadFile.size);
        if (!privateUpload.notice.empty())
            detail += "\n" + privateUpload.notice;
        if (uploadFile.mime.starts_with("image/") && uploadPreview->previewUnavailable())
            detail += "\nNo visual preview is available.";
        if (textReview)
            detail += "\nEditing the text requires a new review.";
    }
    label(uploadDetail, detail, 12, muted);

    const bool trusted = uploadTrustCurrent();
    const bool canChangeHost = editing || reviewing || (failed && trusted && uploadFileIdentity);
    const bool showConsent = hasFile && (reviewing || failed) && uploadFileIdentity && trusted &&
                             !uploadHostAuthority.empty();
    const auto provider = uploadConfig.provider;
    uploadHost->setVisible(canChangeHost || sending || showConsent);
    std::string host = "Host: ";
    host.append(uploadProviderLabel(provider));
    label(uploadHostTitle, host, 13, hostInk, true);
    label(uploadHostAddress, uploadHostAuthority, 12, hostMuted);

    std::string visibility;
    std::string_view credentials;
    if (showConsent) {
        visibility = provider == UploadProvider::Custom ||
                             (provider == UploadProvider::CrafterBin && uploadConfig.secret)
                         ? "Visibility: Requests an unlisted link, not private access."
                         : "Visibility: Anyone with the link can access this upload.";
        visibility += " The host controls retention.";
        if (provider == UploadProvider::Litterbox)
            visibility += " Requested retention: " + uploadConfig.litterboxExpiry + ".";
        else if (provider == UploadProvider::CrafterBin && !uploadConfig.expiryHours.empty())
            visibility += " Requested retention: " + uploadConfig.expiryHours + " hours.";
        if (provider == UploadProvider::Soju)
            credentials = "This host receives your soju account username and password via HTTPS.";
        else if (uploadProviderToken(provider) == "zipline" ||
                 uploadProviderToken(provider) == "chibisafe")
            credentials = "This host receives your API token via HTTPS.";
        else if (provider == UploadProvider::Custom && !uploadConfig.username.empty())
            credentials =
                !Storage::hasUploadPassword(uploadConfig)
                    ? "This host receives your HTTP Basic username via HTTPS."
                    : "This host receives your HTTP Basic username and password. The same "
                      "password is included as the upload password. Both use HTTPS.";
        else if (provider == UploadProvider::Custom && Storage::hasUploadPassword(uploadConfig))
            credentials = "This host receives your upload password via HTTPS.";
    }
    label(uploadVisibility, visibility, 12, hostInk);
    label(uploadCredentials, credentials, 12, hostInk, true);

    uploadButtons[0]->setText(privateUpload.requiresOriginalConsent ? "Upload original"
                              : failed                            ? "Retry upload"
                                                                  : "Upload");
    uploadButtons[1]->setText("Insert into draft");
    uploadButtons[2]->setText("Copy");
    uploadButtons[3]->setText(sending || choosing || reading || preparing ? "Cancel" : "Close");
    uploadButtons[4]->setText("Review text");
    uploadButtons[5]->setText("Make default");
    uploadButtons[6]->setText("Choose host…");
    uploadButtons[7]->setText("Reduce image size");
    const std::array<bool, 8> shown = {showConsent && uploadFile.size <= uploadConfig.maxBytes &&
                                           (!textReview || !uploadText->composing()),
                                       complete,
                                       complete,
                                       true,
                                       editing,
                                       canChangeHost && trusted &&
                                           provider != model.settings.uploads.provider,
                                       canChangeHost,
                                       showConsent && privateUpload.canReduce};
    for (std::size_t i = 0; i < uploadButtons.size(); ++i) {
        auto *button = uploadButtons[i];
        if (!shown[i] && button->visible())
            retireSubtreePointerCapture(*button);
        button->setVisible(shown[i]);
        button->setExcludeSubtreeFromTabOrder(!shown[i]);
        button->setFontSize(12 * scale);
        button->setControlHeight(32 * scale);
        button->setRadius(themeCornerRadius());
        button->label()->setFontFamily(font.family);
        button->label()->setFontFeatures(font.features);
        button->label()->setFontWeight(font.weight);
    }
    uploadHostActions->setVisible(canChangeHost);
    uploadHostActions->setGap(6 * scale);
    uploadActions->setGap(6 * scale);
    uploadHost->setGap(5 * scale);
    uploadHost->setPadding(10 * scale);
    uploadHost->setRadius(themeCornerRadius());
    uploadHost->setFill(hostSurface);
    uploadContent->setGap(10 * scale);
    uploadContent->setPadding(14 * scale);
    uploadPanel->setFill(surface);
    uploadPanel->setBorder(themeForegroundColor("outline_variant"), 1);
    uploadPanel->setRadius(themeCornerRadius());
    uploadPanel->scroll->setContentScale(scale);
    uploadPanel->fit(conversationRect, scale);
}

void Ui::Impl::createPalette() {
    auto overlay = std::make_unique<InputArea>();
    overlay->setZIndex(1300);
    overlay->setVisible(false);
    overlay->setOnClick([this](const InputArea::PointerData &e) {
        if (!inside({palettePanel->x(), palettePanel->y(), palettePanel->width(),
                     palettePanel->height()},
                    e.localX, e.localY))
            dismissPalette();
    });
    palettePanel = static_cast<Box *>(overlay->addChild(std::make_unique<Box>()));
    palettePanel->setDialogStyle();
    auto content =
        ui::column({.align = FlexAlign::Stretch, .gap = 10, .padding = 16},
                   ui::label({.out = &paletteTitle, .text = "Find Anything", .fontSize = 18}),
                   ui::input({.out = &paletteQuery,
                              .placeholder = "Type to filter…",
                              .onChange =
                                  [this](const std::string &value) {
                                      query = value;
                                      selected = 0;
                                      paletteList->setScrollOffset(0);
                                      rebuildMatches();
                                  },
                              .onSubmit = [this](const std::string &) { choose(); }}),
                   ui::scrollView({.out = &paletteList, .flexGrow = 1}),
                   ui::label({.out = &paletteHelp, .text = "↑ ↓ select · Enter open"}));
    paletteList->content()->setAlign(FlexAlign::Stretch);
    palettePanel->addChild(std::move(content));
    palette = scene->addChild(std::move(overlay));
}
void Ui::Impl::showPalette(bool universal) {
    if (pickerOpen()) {
        model.status = reactionTarget ? "Close the reaction picker before opening the palette"
                                      : "Close Insert text before opening the palette";
        return;
    }
    universalPalette = universal;
    paletteTracksBuffers = false;
    paletteTitle->setText(universal ? "Find Anything" : "Chats");
    if (!paletteOpen)
        openPanel(*palettePanel);
    paletteOpen = true;
    selected = 0;
    query.clear();
    paletteQuery->setValue("");
    paletteList->setScrollOffset(0);
    for (auto &[id, pane] : workspace.panes)
        pane.focusComposer = false;
    paletteQuery->setPlaceholder(universal ? "Find a buffer, setting, or command…"
                                           : "Find a conversation…");
    paletteQuery->inputArea()->setTooltip(
        commandLabel(model, universal ? "Find Anything" : "Switch conversation",
                     universal ? "execute-command" : "switch-buffer"));
    paletteHadFocus = dispatcher && dispatcher->focusedArea();
    paletteWasComposerInput = dispatcher && editors.ownsFocus(dispatcher->focusedArea());
    paletteFocus = dispatcher ? dispatcher->captureTabFocus() : InputDispatcher::TabFocusSnapshot{};
    paletteMessageTarget.reset();
    if (const auto view = views.find(workspace.focused); view != views.end())
        paletteMessageTarget = view->second->transcript->selectedMessage();
    palette->setVisible(true);
    rebuildMatches();
    if (dispatcher)
        dispatcher->setFocus(paletteQuery->inputArea());
}
void Ui::Impl::dismissPalette(bool restorePreviousFocus) {
    paletteOpen = false;
    resetPanelOpacity(*palettePanel);
    retireSubtreePointerCapture(*palette);
    palette->setVisible(false);
    if (restorePreviousFocus || dialogs->active()) {
        if (dispatcher) {
            if (restorePreviousFocus)
                dispatcher->setFocus(nullptr);
            if (!restorePreviousFocus || paletteHadFocus)
                dispatcher->restoreTabFocus(std::move(paletteFocus));
        }
    } else if (auto view = views.find(workspace.focused); view != views.end()) {
        auto &target = *view->second;
        if (target.visible() && target.composer->visible()) {
            target.pane.focusComposer = true;
            editors.sync();
        } else {
            target.pane.focusComposer = false;
            if (dispatcher && windowActive)
                dispatcher->restoreTabFocus(std::move(paletteFocus));
        }
    }
    paletteMessageTarget.reset();
}
void Ui::Impl::startJump() {
    if (jumpOpen || pickerOpen() || dialogs->active() || editors.composing())
        return;
    if (dispatcher)
        if (auto *input = dispatcher->focusedArea(); input && input->textInputClient())
            if (const auto *native = dynamic_cast<Input *>(input->textInputClient());
                native && native->composing())
                return;
    if (window.keyboardComposeEnabled && !window.keyboardComposeEnabled(false))
        return;
    if (scene->popupContext())
        scene->popupContext()->closeSelectDropdown();
    jumpServer.assign(selectedServer);
    if (jumpServer.empty())
        if (const auto buffer = model.buffers.find(model.activeBuffer);
            buffer != model.buffers.end())
            jumpServer = buffer->second.server;
    const auto &bindings = keyBindings();
    const auto cancel = bindings.find("cancel");
    jumpCancelBinding = cancel == bindings.end() ? std::string{} : cancel->second;
    auto firstCancel = std::string_view(jumpCancelBinding).substr(0, jumpCancelBinding.find(' '));
    if (firstCancel.starts_with("s-"))
        firstCancel.remove_prefix(2);
    const char reserved =
        firstCancel.size() == 1
            ? ui_logic::jumpHintKey(static_cast<unsigned char>(firstCancel.front()))
            : '\0';
    auto hints = ui_logic::avyHints(model, jumpServer, reserved);
    if (hints.empty()) {
        if (window.keyboardComposeEnabled)
            window.keyboardComposeEnabled(true);
        model.status = "No channels or conversations on the selected network";
        return;
    }
    const bool paletteReturn = paletteOpen;
    const bool inheritReturnFocus = jumpRestorePending && !paletteReturn;
    if (jumpRestorePending)
        completeJumpRestore();
    if (paletteReturn) {
        jumpFocus = std::move(paletteFocus);
        jumpHadFocus = paletteHadFocus;
        jumpWasComposerInput = paletteWasComposerInput;
        paletteOpen = false;
        resetPanelOpacity(*palettePanel);
        palette->setVisible(false);
    } else if (!inheritReturnFocus) {
        jumpHadFocus = dispatcher && dispatcher->focusedArea();
        jumpWasComposerInput = dispatcher && editors.ownsFocus(dispatcher->focusedArea());
    }
    for (std::size_t source = 0; source < pressedPointer.size(); ++source)
        suppressedPointer[source] |= pressedPointer[source];
    if (dispatcher) {
        if (!inheritReturnFocus && !paletteReturn)
            jumpFocus = dispatcher->captureTabFocus();
        cancelPointerCapture();
    }
    jumpTouchActive = false;
    jumpTouchDragged = false;
    jumpRestorePending = false;
    jumpRestoreAfterLayout = false;
    jumpActivationKey = 0;
    jumpPrefix.clear();
    jumpCancelChord.clear();
    jump->begin(std::move(hints));
    jumpOpen = true;
    openPanel(*jump);
    jump->setVisible(true);
    place(*jump, 0, 0, width, height);
    if (dispatcher)
        dispatcher->syncPointerHover();
    for (auto &[id, pane] : workspace.panes)
        pane.focusComposer = false;
    updateJumpCandidates();
    if (dispatcher)
        dispatcher->setFocus(jump);
}
void Ui::Impl::updateJumpCandidates() {
    jumpCandidates.clear();
    for (const auto &hint : jump->hints()) {
        const auto source = model.buffers.find(hint.buffer);
        if (source != model.buffers.end() && !source->second.archived &&
            hint.keys.starts_with(jumpPrefix))
            jumpCandidates.push_back(hint.buffer);
    }
    if (jumpCandidates.empty()) {
        finishJump(false);
        return;
    }
    sidebar->setHintCandidates(jumpCandidates);
    jump->prefix(jumpPrefix);
}
void Ui::Impl::finishJump(bool committed, std::string buffer) {
    if (!jumpOpen)
        return;
    if (committed) {
        const auto source = model.buffers.find(buffer);
        committed = source != model.buffers.end() && !source->second.archived;
    }
    if (window.keyboardComposeEnabled)
        window.keyboardComposeEnabled(true);
    for (std::size_t source = 0; source < pressedPointer.size(); ++source)
        suppressedPointer[source] |= pressedPointer[source];
    cancelPointerCapture();
    jumpOpen = false;
    resetPanelOpacity(*jump);
    jumpRestoreAfterLayout = false;
    jumpActivationKey = 0;
    jumpTouchActive = false;
    jumpTouchDragged = false;
    jump->setVisible(false);
    if (dispatcher)
        dispatcher->syncPointerHover();
    sidebar->clearHintCandidates(committed);
    jumpCandidates.clear();
    jumpPrefix.clear();
    jumpCancelChord.clear();
    jump->begin({});
    if (committed) {
        jumpRestorePending = false;
        changeBuffer(buffer);
    } else
        jumpRestorePending = true;
}
bool Ui::Impl::completeJumpRestore() {
    if (!jumpRestorePending)
        return false;
    const bool queuedOffset = sidebar->finishHintFocusRestore();
    jumpRestorePending = false;
    jumpRestoreAfterLayout = false;
    return queuedOffset;
}
bool Ui::Impl::restoreJumpFocus(bool afterLayout) {
    if (!jumpRestorePending || jumpOpen || afterLayout != jumpRestoreAfterLayout)
        return false;
    restoringJumpFocus = true;
    jumpRevealQueued = false;
    if (dispatcher) {
        dispatcher->setFocus(nullptr);
        if (jumpHadFocus) {
            jumpFocus.index.reset();
            if (afterLayout) {
                dispatcher->restoreTabFocus(std::move(jumpFocus));
                if (!dispatcher->focusedArea())
                    if (const auto found = views.find(workspace.focused);
                        found != views.end() && found->second->visible()) {
                        const auto &view = *found->second;
                        if (jumpWasComposerInput && view.composer->visible())
                            dispatcher->restoreTabFocus(
                                {.index = std::nullopt,
                                 .key = "composer:" + std::to_string(workspace.focused) + ":input",
                                 .fallbackKey = std::nullopt});
                        if (!dispatcher->focusedArea() && view.transcript->visible() &&
                            view.transcript->width() > 0 && view.transcript->height() > 0)
                            dispatcher->restoreTabFocus(
                                {.index = std::nullopt,
                                 .key = "transcript:" + std::to_string(workspace.focused) +
                                        ":keyboard",
                                 .fallbackKey = std::nullopt});
                    }
            } else if (jumpFocus.key && !jumpFocus.key->empty())
                dispatcher->restoreTabFocus(
                    {.index = std::nullopt, .key = jumpFocus.key, .fallbackKey = std::nullopt});
        }
    }
    restoringJumpFocus = false;
    if (!afterLayout && dispatcher && jumpHadFocus && !dispatcher->focusedArea()) {
        // Keep the full snapshot until actual child layout has rebound native targets.
        jumpRestoreAfterLayout = true;
        scene->markLayoutDirty();
        return false;
    }
    const bool queuedOffset = completeJumpRestore();
    return afterLayout && (jumpRevealQueued || queuedOffset);
}
bool Ui::Impl::synchronizeInput(bool geometryPending) {
    if (!jumpRestorePending && !geometryPending)
        return true;
    if (restoringJumpFocus && dispatcher && dispatcher->focusedArea() && !geometryPending)
        return true;
    if (inputSynchronizing || scene->inLayout || currentUiPhase() == UiPhase::Layout ||
        currentUiPhase() == UiPhase::Render)
        return false;
    if (!window.synchronizeLayout)
        throw std::runtime_error(
            "A native layout synchronizer is required for input geometry/focus");
    inputSynchronizing = true;
    struct ResetSynchronization {
        bool &value;
        ~ResetSynchronization() { value = false; }
    } reset{inputSynchronizing};
    if (!window.synchronizeLayout())
        throw std::runtime_error("Cannot prepare native input: rendering context unavailable");
    if (jumpRestorePending)
        throw std::runtime_error("Native layout did not resolve the pending focus return");
    return true;
}
bool Ui::Impl::synchronizeKeyInput(std::uint32_t sym) {
    const bool geometryKey = Input::usesTextGeometry(sym);
    const auto dirtyInput = [this] {
        auto *area = dispatcher ? dispatcher->focusedArea() : nullptr;
        if (!visibleWithinNode(area, scene.get()))
            return false;
        auto *input = nativeInputFor(area);
        return input && (inputGeometryPending || input->textGeometryDirty());
    };
    if (!synchronizeInput(geometryKey && dirtyInput()))
        return false;
    if (geometryKey && dirtyInput())
        throw std::runtime_error("Native layout did not prepare focused input geometry");
    return true;
}
bool Ui::Impl::synchronizePointerInput(float x, float y, bool targetInput, bool pendingReplay) {
    retireHiddenPointerCapture();
    const auto currentInput = [this, x, y, targetInput, pendingReplay]() -> Input * {
        if (!dispatcher)
            return nullptr;
        if (auto *captured = dispatcher->capturedArea())
            return nativeInputFor(captured);
        if (targetInput)
            return nativeInputFor(dispatcher->inputAreaAt(x, y));
        auto *area = pendingReplay ? dispatcher->pendingTouchPressArea() : nullptr;
        return area && area->enabled() && visibleWithinNode(area, scene.get())
                   ? nativeInputFor(area)
                   : nullptr;
    };
    bool geometryPending = inputGeometryPending && targetInput;
    if (inputGeometryPending && !targetInput && dispatcher) {
        geometryPending = dispatcher->pointerCaptured();
        if (!geometryPending && pendingReplay) {
            auto *area = dispatcher->pendingTouchPressArea();
            geometryPending = area && area->enabled() && visibleWithinNode(area, scene.get());
        }
    }
    if (!geometryPending) {
        auto *input = currentInput();
        geometryPending = input && input->textGeometryDirty();
    }
    if (!geometryPending && (!targetInput || !jumpRestorePending))
        return true;
    if (!synchronizeInput(geometryPending))
        return false;
    retireHiddenPointerCapture();
    auto *input = currentInput();
    if (inputGeometryPending || (input && input->textGeometryDirty()))
        throw std::runtime_error("Native layout did not prepare pointer input geometry");
    return true;
}
void Ui::Impl::rebuildMatches(bool keepSelection) {
    auto text = universalPalette ? trimPaletteQuery(query) : std::string_view(query);
    const auto scope = paletteScope(text, universalPalette);
    std::vector<std::string_view> terms;
    if (universalPalette && scope != PaletteScope::History) {
        auto rest = text;
        while (!rest.empty()) {
            const auto end = rest.find_first_of(" \t\r\n\f\v");
            terms.push_back(rest.substr(0, end));
            rest = end == rest.npos ? std::string_view{} : trimPaletteQuery(rest.substr(end));
        }
    }

    struct Ranked {
        PaletteMatch match;
        int score;
        const Buffer *chat = nullptr;
        std::uint64_t viewRank = 0;
    };
    std::vector<Ranked> found;
    const bool mixed = scope == PaletteScope::All && !text.empty();
    if (scope == PaletteScope::Commands || mixed) {
        const auto active = model.buffers.find(model.activeBuffer);
        const bool networkLog = active != model.buffers.end() && active->second.kind == "server";
        for (const auto &[name, command] : bindingCommands()) {
            if ((networkLog && name == "close-buffer") || (name == "restart" && !window.restart))
                continue;
            const int score =
                terms.empty() ? 1 : ui_logic::paletteScore(terms, command.label, name);
            if (!score)
                continue;
            std::string label;
            if (name.starts_with('/')) {
                command_completion::openNameSpan(label);
                irc_detail::appendEscaped(label, name);
                label += "</span>";
                irc_detail::appendEscaped(
                    label,
                    commandLabel(model, std::string_view(command.label).substr(name.size()), name));
                label += "    [";
                command_completion::openNameSpan(label);
                irc_detail::appendEscaped(label, name);
                label += "</span>]";
            } else
                label = commandLabel(model, command.label, name) + "    [" + name + "]";
            found.push_back(
                {{PaletteKind::Command, name, std::move(label), paletteCommandIcon(name)}, score});
        }
    }
    if (scope == PaletteScope::Settings || mixed)
        for (auto &setting : dialogs->matchSettings(terms))
            found.push_back({{PaletteKind::Setting, std::move(setting.id), std::move(setting.label),
                              "settings"},
                             setting.score});

    const bool buffers = scope == PaletteScope::All || scope == PaletteScope::Buffers ||
                         scope == PaletteScope::Channels || scope == PaletteScope::Dms;
    const bool snapshot = buffers && (!paletteTracksBuffers || keepSelection);
    paletteTracksBuffers = buffers;
    if (snapshot) {
        paletteSources.clear();
        paletteSources.reserve(model.buffers.size());
    }
    if (buffers) {
        const bool recent = scope == PaletteScope::All && text.empty();
        for (const auto &[id, buffer] : model.buffers) {
            const auto caption = serverDisplayName(model, buffer.server);
            if (snapshot)
                paletteSources.push_back({id, buffer.target, buffer.title, std::string(caption),
                                          buffer.kind, buffer.archived});
            const bool channel = buffer.kind == "channel", dm = buffer.kind == "query";
            const bool chat = channel || dm;
            if ((scope == PaletteScope::Channels && !channel) ||
                (scope == PaletteScope::Dms && !dm) || (recent && (!chat || buffer.archived)))
                continue;
            const auto name = buffer.kind == "server" ? caption
                              : universalPalette && !chat && !buffer.title.empty()
                                  ? std::string_view(buffer.title)
                                  : std::string_view(buffer.target);
            auto primary = name;
            if (channel && primary.starts_with('#'))
                primary.remove_prefix(1);
            int score = 1;
            if (!terms.empty()) {
                score = ui_logic::paletteScore(terms, primary,
                                               buffer.server.empty() ? std::string_view{} : caption,
                                               buffer.server);
                if (!score)
                    continue;
            }
            auto label = std::string(name);
            if (buffer.kind != "server" && buffer.kind != "summary" &&
                (!universalPalette || !buffer.server.empty()))
                label += "  ·  " + std::string(caption);
            if (scope == PaletteScope::Buffers && !text.empty() &&
                ui_logic::fuzzy(text, label) <= -100000 &&
                ui_logic::fuzzy(text, buffer.target + "  ·  " + buffer.server) <= -100000)
                continue;
            if (universalPalette && buffer.archived)
                label += "  ·  Archived";
            found.push_back({{PaletteKind::Buffer, id, std::move(label), paletteBufferIcon(buffer)},
                             score,
                             chat ? &buffer : nullptr,
                             chat ? workspace.lastViewed(id) : 0});
        }
    }

    std::stable_sort(found.begin(), found.end(), [](const Ranked &a, const Ranked &b) {
        if (a.score != b.score)
            return a.score > b.score;
        if (bool(a.chat) != bool(b.chat))
            return a.chat != nullptr;
        if (a.viewRank != b.viewRank)
            return a.viewRank > b.viewRank;
        return a.chat && chatActivityBefore(*a.chat, *b.chat);
    });
    if (!text.empty() && (scope == PaletteScope::History || mixed))
        found.push_back({{PaletteKind::History, std::string(text),
                          "Search messages for “" + std::string(text) + "”", "search"},
                         0});

    if (keepSelection && selected < matches.size()) {
        const auto &previous = matches[selected];
        const auto retained = std::ranges::find_if(found, [&](const Ranked &item) {
            return item.match.kind == previous.kind && item.match.id == previous.id;
        });
        if (retained != found.end())
            selected = std::size_t(retained - found.begin());
    }
    matches.clear();
    matches.reserve(found.size());
    for (auto &item : found)
        matches.push_back(std::move(item.match));
    selected = std::min(selected, matches.empty() ? std::size_t(0) : matches.size() - 1);
    rebuildPaletteRows();
    if (scope == PaletteScope::All && text.empty())
        paletteHelp->setText("> commands · # channels · @ DMs · settings: · messages:");
    else if (scope == PaletteScope::History && text.empty())
        paletteHelp->setText("Type text to search saved messages.");
    else
        paletteHelp->setText(commandLabel(
            model, matches.empty() ? "No matches · Cancel" : "↑ ↓ select · Enter open · Cancel",
            "cancel"));
}
void Ui::Impl::rebuildPaletteRows() {
    for (auto *row : paletteRows)
        paletteList->content()->removeChild(row);
    paletteRows.clear();
    // Only a bounded picker page is instantiated, without hiding any match from navigation.
    paletteStart = (selected / 80) * 80;
    const auto end = std::min(matches.size(), paletteStart + 80);
    for (std::size_t i = paletteStart; i < end; ++i) {
        const auto &match = matches[i];
        auto row = ui::button({.text = match.label,
                               .selected = i == selected,
                               .contentAlign = ButtonContentAlign::Start,
                               .variant = ButtonVariant::Ghost,
                               .onClick = [this, i] {
                                   selected = i;
                                   choose();
                               }});
        row->setOpaqueSurface(true);
        if (match.kind == PaletteKind::Command && match.id.starts_with('/'))
            row->label()->setUseMarkup(true);
        row->label()->setFontFamily(themeUiFont().family);
        row->label()->setFontFeatures(themeUiFont().features);
        row->label()->setFontWeight(themeUiFont().weight);
        row->setFontSize(14 * scale);
        row->setGlyph(match.icon);
        row->setGlyphSize(18 * scale);
        row->setControlHeight(std::max(32.f, 36 * scale));
        row->setRadius(themeCornerRadius());
        paletteRows.push_back(
            static_cast<Button *>(paletteList->content()->addChild(std::move(row))));
    }
}
void Ui::Impl::choose() {
    if (matches.empty())
        return;
    const auto &match = matches[std::min(selected, matches.size() - 1)];
    const auto kind = match.kind;
    const auto value = match.id;
    const bool commands = kind == PaletteKind::Command;
    if (commands && value == "jump-channel") {
        startJump();
        if (!paletteOpen)
            paletteMessageTarget.reset();
    } else if (commands && (value == "message-prev" || value == "message-next" ||
                            value == "message-reply" || value == "message-react" ||
                            value == "insert-text")) {
        auto target = std::move(paletteMessageTarget);
        dismissPalette(true);
        if (target && (value == "message-reply" || value == "message-react"))
            run(value + ":" + target->buffer + "\n" + std::to_string(target->identity));
        else
            run(value);
    } else {
        dismissPalette();
        if (commands) {
            run(value);
        } else if (kind == PaletteKind::Setting) {
            dialogs->openSetting(value);
            for (auto &[id, pane] : workspace.panes)
                pane.focusComposer = false;
        } else {
            if (universalPalette && dialogs->settingsOpen())
                dialogs->dismiss();
            if (kind == PaletteKind::History)
                queue(model, "global-search", {}, value);
            else
                changeBuffer(value);
        }
    }
    refresh();
}
Ui::Impl::PaneView *Ui::Impl::activePaneView() const {
    const auto pane = views.find(workspace.focused);
    return pane == views.end() ? nullptr : pane->second;
}
FurnaceSurface *Ui::Impl::activeFurnace() const {
    const auto *pane = activePaneView();
    return pane ? pane->transcript->gameSurface() : nullptr;
}
void Ui::Impl::pauseFurnace() {
    if (auto *game = activeFurnace())
        game->pause();
}
void Ui::Impl::focus(std::uint64_t id, bool focusComposer) {
    if (!workspace.panes.contains(id))
        return;
    if (const auto *pane = activePaneView(); pane && (focusComposer || id != workspace.focused))
        pane->withRide([](auto &ride) { ride.pause(); });
    if (auto *game = activeFurnace(); game && game->playing()) {
        if (!game->actionGame())
            game->pause();
        else if (id != workspace.focused)
            game->shelve();
        else
            focusComposer = false;
    }
    if (textInsertion && id != textInsertion->pane)
        finishPicker({}, false);
    workspace.focus(id);
    model.activeBuffer = workspace.panes.at(id).buffer;
    if (const auto buffer = model.buffers.find(model.activeBuffer);
        buffer != model.buffers.end() && !buffer->second.server.empty()) {
        const auto last = lastServerBuffer.find(buffer->second.server);
        shellDirty |= selectedServer != buffer->second.server || last == lastServerBuffer.end() ||
                      last->second != buffer->first;
        selectedServer = buffer->second.server;
        lastServerBuffer[selectedServer] = buffer->first;
    }
    conversationFocus = focusComposer ? id : 0;
    for (auto &[paneId, pane] : workspace.panes)
        pane.focusComposer = focusComposer && paneId == id;
}
void Ui::Impl::changeBuffer(std::string_view id) {
    if (!model.buffers.contains(std::string(id)))
        return;
    if (id == ChatSummariesBufferId)
        summaryReadySource.clear();
    if (auto *game = activeFurnace(); game && game->playing()) {
        if (!game->actionGame())
            game->pause();
        else if (workspace.panes.at(workspace.focused).buffer != id)
            game->shelve();
    }
    focus(workspace.open(id));
    if (paletteOpen)
        dismissPalette();
}
void Ui::Impl::selectServer(std::string_view name) {
    const bool known = model.networks.contains(std::string(name)) ||
                       std::any_of(model.servers.begin(), model.servers.end(),
                                   [&](const auto &server) { return server.name == name; });
    if (!known)
        return;
    if (selectedServer == name) {
        const auto current = model.buffers.find(model.activeBuffer);
        if (current != model.buffers.end() && current->second.server == name)
            return;
    } else {
        selectedServer = name;
        shellDirty = true;
    }
    if (const auto last = lastServerBuffer.find(selectedServer); last != lastServerBuffer.end()) {
        const auto buffer = model.buffers.find(last->second);
        if (buffer != model.buffers.end() && buffer->second.server == selectedServer &&
            !buffer->second.archived) {
            changeBuffer(buffer->first);
            return;
        }
    }
    auto log = model.buffers.end();
    for (auto it = model.buffers.begin(); it != model.buffers.end(); ++it) {
        const auto &buffer = it->second;
        if (buffer.server != selectedServer || buffer.archived)
            continue;
        if (buffer.kind == "channel" || buffer.kind == "query") {
            changeBuffer(it->first);
            return;
        }
        if (buffer.kind == "server" && log == model.buffers.end())
            log = it;
    }
    if (log != model.buffers.end())
        changeBuffer(log->first);
}
void Ui::Impl::persistShell() {
    if (!shellDirty)
        return;
    auto &state = model.settings.workspace;
    state["selected_server"] = selectedServer;
    std::erase_if(state, [&](const auto &entry) {
        return entry.first.starts_with("last_buffer:") &&
               !lastServerBuffer.contains(entry.first.substr(12));
    });
    for (const auto &[server, buffer] : lastServerBuffer)
        if (const auto found = state.find("last_buffer:" + server);
            found == state.end() || found->second != buffer)
            state["last_buffer:" + server] = buffer;
    shellDirty = false;
}
void Ui::Impl::menu(Node &anchor, std::vector<ContextMenuEntry> entries,
                    std::vector<std::string> commands,
                    std::optional<InputArea::PointerData> pointer) {
    if (!anchor.popupContext())
        return;
    float x = 0, y = 0;
    Node::absolutePosition(&anchor, x, y);
    SelectPopupContext::DropdownRequest request{};
    request.anchorX = static_cast<std::int32_t>(x);
    request.anchorY = static_cast<std::int32_t>(y);
    request.anchorWidth = static_cast<std::int32_t>(std::max(1.f, anchor.width()));
    request.anchorHeight = static_cast<std::int32_t>(std::max(1.f, anchor.height()));
    request.pointerContextMenu = pointer.has_value();
    if (pointer) {
        request.anchorX = static_cast<std::int32_t>(pointer->sceneX);
        request.anchorY = static_cast<std::int32_t>(pointer->sceneY);
        request.anchorWidth = request.anchorHeight = 1;
        request.inputSerial = pointer->serial;
    }
    request.menuWidth = 260 * scale;
    request.maxMenuWidth = 440 * scale;
    request.fontSize = 14 * scale;
    request.font = themeUiFont();
    request.maxVisibleOptions = 14;
    request.menu = std::move(entries);
    SelectPopupContext::DropdownCallbacks callbacks{};
    callbacks.onSelect = [this, commands = std::move(commands)](std::size_t value) mutable {
        if (value < commands.size())
            pending.push_back(std::move(commands[value]));
    };
    anchor.popupContext()->openSelectDropdown(request, std::move(callbacks));
}
void Ui::Impl::paneMenu(std::uint64_t id, Node &anchor, bool includeHiddenTools,
                        std::optional<InputArea::PointerData> pointer) {
    const auto pane = workspace.panes.find(id);
    if (pane == workspace.panes.end())
        return;
    std::string prefix;
    prefix.reserve(16 + pane->second.buffer.size());
    prefix.append("buffer-command:").append(pane->second.buffer).push_back('\n');
    std::vector<std::string> commands;
    commands.reserve(15);
    std::vector<ContextMenuEntry> entries;
    entries.reserve(12);
    const auto source = model.buffers.find(pane->second.buffer);
    if (source != model.buffers.end()) {
        ContextMenuEntry heading{};
        heading.label = source->second.kind == "server" ? "Server log" : source->second.target;
        const auto networkName = serverDisplayName(model, source->second.server);
        if (!networkName.empty() &&
            (source->second.kind == "server" || networkName != source->second.server))
            heading.label.append(" · ").append(networkName);
        heading.icon = source->second.kind == "channel" ? "hash"
                       : source->second.kind == "query" ? "user"
                                                        : "server";
        heading.header = true;
        entries.push_back(std::move(heading));
    }
    ContextMenuEntry navigation{};
    navigation.label = "Navigation";
    navigation.icon = "compass";
    navigation.children.reserve(3);
    navigation.children.push_back(
        menuLeaf(commands, commandLabel(model, "Switch conversation", "switch-buffer"), "messages",
                 "switch-buffer"));
    navigation.children.push_back(
        menuLeaf(commands, commandLabel(model, "Jump on selected network", "jump-channel"), "scan",
                 "jump-channel"));
    navigation.children.push_back(menuLeaf(commands, "Mentions and reactions", "at", "global-mentions"));
    navigation.children.push_back(menuLeaf(commands, "Global history search…", "search", "global-search"));
    navigation.children.push_back(menuLeaf(commands, "Message bookmarks", "bookmark", "bookmarks"));
    navigation.children.push_back(
        menuLeaf(commands, "Chat summary history", "robot", "show-chat-summaries"));
    const auto nextNavigation = nextSidebarChoice(workspace.navigationMode, navigationRegularMode);
    navigation.children.push_back(
        menuLeaf(commands,
                 commandLabel(model,
                              sidebarModeToggleLabel("Channels", workspace.navigationMode,
                                                     navigationRegularMode),
                              "toggle-navigation"),
                 nextNavigation == SidebarMode::Expanded  ? "layout-sidebar-left-expand"
                 : nextNavigation == SidebarMode::Compact ? "layout-sidebar-left-collapse"
                                                          : "eye-off",
                 "toggle-navigation"));
    entries.push_back(std::move(navigation));
    if (source != model.buffers.end() && source->second.kind == "summary") {
        entries.push_back(menuLeaf(commands, "Close buffer", "trash", prefix + "close-buffer"));
        menu(anchor, std::move(entries), std::move(commands), std::move(pointer));
        return;
    }
    if (source != model.buffers.end() && source->second.kind == "mentions") {
        entries.push_back(menuLeaf(commands, "Filter activity…", "filter", "activity-filter"));
        menu(anchor, std::move(entries), std::move(commands), std::move(pointer));
        return;
    }
    if (source != model.buffers.end()) {
        const auto &buffer = source->second;
        if (includeHiddenTools) {
            entries.push_back(menuLeaf(commands,
                                       commandLabel(model, "Search conversation", "search"),
                                       "search", prefix + "search"));
            if (buffer.kind == "channel")
                entries.push_back(menuLeaf(
                    commands,
                    commandLabel(model,
                                 sidebarModeToggleLabel("People", model.settings.peopleMode,
                                                        peopleRegularMode),
                                 "toggle-people"),
                    "users", prefix + "toggle-people"));
        }
        if (buffer.kind == "channel" || buffer.kind == "query") {
            const bool configured = !model.settings.chatSummary.command.empty();
            entries.push_back(
                menuLeaf(commands, configured ? "Summarize recent messages" : "Set up chat summaries…",
                         "robot", prefix + "summarize-chat"));
            if (configured) {
                entries.push_back(menuLeaf(commands, "Summarize a topic…", "target",
                                           prefix + "choose-summary-topic"));
                if (includeHiddenTools)
                    entries.push_back(menuLeaf(commands, "Chat summary history", "history",
                                               "show-chat-summaries"));
                ContextMenuEntry count{};
                count.label = "Summary message count";
                count.children =
                    summaryCountChoices(commands, model.settings.chatSummary.messageCount);
                entries.push_back(std::move(count));
            }
            const auto &pins = model.settings.pinnedBuffers;
            const bool pinned = std::find(pins.begin(), pins.end(), source->first) != pins.end();
            entries.push_back(menuLeaf(commands, pinned ? "Unpin chat" : "Pin chat",
                                       pinned ? "unpin" : "pin",
                                       prefix + (pinned ? "unpin-buffer" : "pin-buffer")));
            const auto foolOverride =
                foolBufferOverride(model.settings, source->first, buffer.target);
            ContextMenuEntry fools{};
            fools.label = "Fools";
            fools.icon = "user-x";
            fools.children.push_back(menuRadio(commands, "Use individual settings", "",
                                               prefix + "individual-fools", !foolOverride));
            fools.children.push_back(menuRadio(commands, "Show fools", "eye", prefix + "show-fools",
                                               foolOverride == true));
            fools.children.push_back(menuRadio(commands, "Hide fools", "eye-off",
                                               prefix + "hide-fools", foolOverride == false));
            entries.push_back(std::move(fools));
            const auto notificationOverride = buffer.conversationNotificationLevel();
            const bool muted = effectiveNotificationLevel(model.settings, buffer) ==
                               NotificationLevel::Muted;
            entries.push_back(menuLeaf(commands, muted ? "Unmute" : "Mute",
                                       muted ? "bell" : "bell-off",
                                       prefix + (muted ? "unmute-buffer" : "mute-buffer")));
            ContextMenuEntry notifications{};
            notifications.label = "Notifications";
            notifications.icon = "bell";
            const auto addLevel = [&](NotificationLevel level, std::string caption) {
                notifications.children.push_back(menuRadio(
                    commands, std::move(caption), "", prefix + "notification-level:" +
                        std::string(notificationName(level)), notificationOverride == level));
            };
            addLevel(NotificationLevel::Inherit,
                     "Use network default (" +
                         std::string(notificationName(networkNotificationLevel(model.settings,
                                                                               buffer.server))) +
                         ")");
            for (auto level : notificationLevels)
                addLevel(level, std::string(notificationName(level)));
            entries.push_back(std::move(notifications));
            entries.push_back(
                menuLeaf(commands, buffer.archived ? "Unarchive" : "Archive",
                         buffer.archived ? "archive-off" : "archive",
                         prefix + (buffer.archived ? "unarchive-buffer" : "archive-buffer")));
            const auto &layouts = model.settings.messageLayouts;
            const auto selected = layouts.find(buffer.id);
            ContextMenuEntry display{};
            display.label = "Message display";
            display.icon = "layout-list";
            display.children.reserve(4);
            display.children.push_back(
                menuRadio(commands, "Message bubbles", "messages", prefix + "message-style:bubbles",
                          selected != layouts.end() && selected->second == MessageLayout::Bubbles));
            display.children.push_back(
                menuRadio(commands, "Traditional IRC", "list", prefix + "message-style:irc",
                          selected != layouts.end() && selected->second == MessageLayout::Irc));
            display.children.push_back(menuRadio(
                commands, "Traditional · two-line", "layout-list", prefix + "message-style:stacked",
                selected != layouts.end() && selected->second == MessageLayout::Stacked));
            display.children.push_back(menuRadio(commands, "Use global default", "settings",
                                                 prefix + "message-style:default",
                                                 selected == layouts.end()));
            entries.push_back(std::move(display));
        }
        ContextMenuEntry history{};
        history.label = "History";
        history.icon = "history";
        history.children.push_back(
            menuLeaf(commands, "Load older messages", "history", prefix + "load-history"));
        const auto view = views.find(id);
        const auto mentions =
            view == views.end() ? MentionNavigation{} : view->second->titleLine->overflowMentions();
        if (mentions.count) {
            auto older = menuLeaf(commands, "Older mention", "arrow-up", prefix + "mention-older");
            older.enabled = mentions.older;
            history.children.push_back(std::move(older));
            history.children.push_back(
                menuLeaf(commands,
                         "Mark conversation read (" + std::to_string(mentions.count) +
                             (mentions.count == 1 ? " mention)" : " mentions)"),
                         "checks", prefix + "mention-read"));
            auto newer =
                menuLeaf(commands, "Newer mention", "arrow-down", prefix + "mention-newer");
            newer.enabled = mentions.newer;
            history.children.push_back(std::move(newer));
        } else
            history.children.push_back(
                menuLeaf(commands, "Mark read", "checks", prefix + "mark-read"));
        auto details =
            menuLeaf(commands, "Conversation details / topic", "info-circle", prefix + "topic");
        auto override = model.settings.channelPresence.find(pane->second.buffer);
        if (override == model.settings.channelPresence.end())
            override = model.settings.channelPresence.find(buffer.target);
        const bool global = override == model.settings.channelPresence.end() ||
                            override->second == PresenceMode::Global;
        ContextMenuEntry presence{};
        presence.label = "Presence";
        presence.icon = "users";
        presence.children.reserve(4);
        presence.children.push_back(
            menuRadio(commands, "Use global mode", "settings", prefix + "presence:global", global));
        presence.children.push_back(menuRadio(commands, "All", "eye", prefix + "presence:all",
                                              !global && override->second == PresenceMode::All));
        presence.children.push_back(menuRadio(commands, "Smart", "filter",
                                              prefix + "presence:smart",
                                              !global && override->second == PresenceMode::Smart));
        presence.children.push_back(menuRadio(commands, "Hidden", "eye-off",
                                              prefix + "presence:hidden",
                                              !global && override->second == PresenceMode::Hidden));
        entries.push_back(std::move(presence));
        entries.push_back(std::move(history));
        entries.push_back(std::move(details));
        if (buffer.kind == "channel")
            entries.push_back(
                menuLeaf(commands, "Channel tools…", "settings", prefix + "channel-tools"));
        if (!buffer.server.empty() && buffer.kind != "mentions")
            entries.push_back(
                menuLeaf(commands, "Channel directory…", "list", prefix + "channel-directory"));
        if (buffer.kind != "server") {
            ContextMenuEntry separator{};
            separator.separator = true;
            entries.push_back(std::move(separator));
            entries.push_back(menuLeaf(commands, "Close buffer", "trash", prefix + "close-buffer"));
        }
    }
    menu(anchor, std::move(entries), std::move(commands), std::move(pointer));
}
void Ui::Impl::nickMenu(std::string_view buffer, std::string_view nick,
                        std::optional<InputArea::PointerData> pointer) {
    const auto source = model.buffers.find(std::string(buffer));
    if (source == model.buffers.end() || nick.empty())
        return;
    Node *anchor = views.contains(workspace.focused)
                       ? static_cast<Node *>(views.at(workspace.focused))
                       : scene.get();
    if (!pointer && dispatcher && dispatcher->focusedArea() &&
        visibleWithinNode(dispatcher->focusedArea(), scene.get()))
        anchor = dispatcher->focusedArea();
    const std::string identity(nick),
        prefix = "nick-action:" + source->first + "\n" + identity + "\n";
    std::vector<std::string> commands;
    commands.reserve(7);
    auto message = menuLeaf(commands, "Message " + identity, "message", prefix + "query");
    auto whois = menuLeaf(commands, "Whois " + identity, "id", prefix + "whois");
    ContextMenuEntry relationship{};
    relationship.label = "Relationship";
    relationship.icon = "users";
    relationship.children.reserve(2);
    auto friendEntry = menuLeaf(commands, "Friend", "star", prefix + "friend");
    friendEntry.checkmark = true;
    friendEntry.toggleState = isFriend(model, source->second.server, identity) ? 1 : 0;
    relationship.children.push_back(std::move(friendEntry));
    if (!source->second.server.empty()) {
        const auto *rule = findFoolRule(model, source->second.server, identity);
        const bool all = rule && rule->server.empty();
        const auto foolPrefix = prefix + (all ? "fool-all:" : "fool-network:");
        ContextMenuEntry fool{};
        fool.label = "Fool";
        fool.icon = "user-x";
        ContextMenuEntry scope{};
        scope.label = all ? "All networks" : "This network";
        scope.header = true;
        fool.children.push_back(std::move(scope));
        fool.children.push_back(menuRadio(commands, foolDefaultLabel(model.settings.foolDisplay),
                                          "", foolPrefix + "default", rule && !rule->display));
        for (std::size_t i = 0; i < std::size(foolTreatmentNames); ++i)
            fool.children.push_back(menuRadio(commands, std::string(foolTreatmentNames[i]), "",
                                              foolPrefix + std::to_string(i),
                                              rule && rule->display == FoolDisplay(i)));
        if (rule)
            fool.children.push_back(
                menuLeaf(commands, "Remove from Fools", "trash", foolPrefix + "remove"));
        relationship.children.push_back(std::move(fool));
    }
    ContextMenuEntry appearance{};
    appearance.label = "Appearance";
    appearance.icon = "palette";
    appearance.children.reserve(2);
    appearance.children.push_back(
        menuLeaf(commands, "Nick color…", "color-picker", "nick-color:" + identity));
    appearance.children.push_back(
        menuLeaf(commands, "Use palette color", "restore", prefix + "palette"));
    auto insert =
        menuLeaf(commands, "Insert nick", "at", "insert-nick:" + source->first + "\n" + identity);
    std::vector<ContextMenuEntry> entries;
    entries.reserve(6);
    entries.push_back(std::move(message));
    entries.push_back(std::move(whois));
    entries.push_back(std::move(insert));
    const auto runtime = model.networks.find(source->second.server);
    if (runtime != model.networks.end() &&
        Dialogs::moderationAllowed(model, source->first, identity)) {
        const auto &network = runtime->second;
        const auto target = std::find_if(
            source->second.nicks.begin(), source->second.nicks.end(), [&](const auto &member) {
                return irc::casefold(member.name, network.caseMapping) ==
                       irc::casefold(identity, network.caseMapping);
            });
        ContextMenuEntry moderation{};
        moderation.label = "Moderation";
        moderation.icon = "users";
        for (const auto &[status, caption] :
             {std::pair{'o', "operator"}, {'h', "half-operator"}, {'v', "voice"}}) {
            if (!channelStatusSupported(network, status))
                continue;
            const bool held = channelHasStatus(network, *target, status);
            moderation.children.push_back(menuLeaf(
                commands, std::string(held ? "Remove " : "Grant ") + caption,
                held ? "user-x" : "users", prefix + "moderate:" + (held ? "-" : "+") + status));
        }
        moderation.children.push_back(
            menuLeaf(commands, "Kick…", "user-x", prefix + "moderate:kick"));
        if (channelModeGroup(network, 'b') == 0) {
            moderation.children.push_back(
                menuLeaf(commands, "Ban…", "user-x", prefix + "moderate:ban"));
            moderation.children.push_back(
                menuLeaf(commands, "Ban and kick…", "user-x", prefix + "moderate:kickban"));
        }
        if (channelModeGroup(network, 'q') == 0 && !channelStatusSupported(network, 'q')) {
            moderation.children.push_back(
                menuLeaf(commands, "Quiet…", "bell-off", prefix + "moderate:quiet"));
            moderation.children.push_back(
                menuLeaf(commands, "Unquiet…", "bell", prefix + "moderate:unquiet"));
        }
        entries.push_back(std::move(moderation));
    }
    ContextMenuEntry separator{};
    separator.separator = true;
    entries.push_back(std::move(separator));
    entries.push_back(std::move(relationship));
    entries.push_back(std::move(appearance));
    menu(*anchor, std::move(entries), std::move(commands), std::move(pointer));
}

BufferChromeCallbacks Ui::Impl::chromeCallbacks() {
    return {.command =
                [this](std::uint64_t id, std::string_view command) {
                    const auto pane = workspace.panes.find(id);
                    if (pane == workspace.panes.end())
                        return;
                    std::string intent;
                    intent.reserve(16 + pane->second.buffer.size() + command.size());
                    intent.append("buffer-command:").append(pane->second.buffer).push_back('\n');
                    intent.append(command);
                    pending.push_back(std::move(intent));
                },
            .paneMenu =
                [this](std::uint64_t id, Node &anchor, bool includeHiddenTools,
                       std::optional<InputArea::PointerData> pointer) {
                    paneMenu(id, anchor, includeHiddenTools, std::move(pointer));
                },
            .topic = [this](std::uint64_t id, Node &anchor,
                            std::optional<InputArea::PointerData>) { showTopic(id, anchor); },
            .summaryMenu = [this](std::uint64_t id, Node &anchor,
                                  const InputArea::PointerData &pointer) {
                const auto pane = workspace.panes.find(id);
                if (pane == workspace.panes.end() || !statusControlsAvailable())
                    return;
                std::vector<std::string> commands;
                auto entries =
                    summaryCountChoices(commands, model.settings.chatSummary.messageCount, true);
                entries.push_back(menuLeaf(commands, "Summarize a topic…", "target",
                                           "buffer-command:" + pane->second.buffer +
                                               "\nchoose-summary-topic"));
                entries.push_back(
                    menuLeaf(commands, "Chat summary history", "history", "show-chat-summaries"));
                menu(anchor, std::move(entries), std::move(commands), pointer);
            }};
}

void Ui::Impl::showTopic(std::uint64_t id, Node &anchor) {
    const auto pane = workspace.panes.find(id);
    if (pane == workspace.panes.end() || paletteOpen || jumpOpen || pickerOpen() ||
        dialogs->active() || media->modalActive())
        return;
    const auto buffer = model.buffers.find(pane->second.buffer);
    if (buffer == model.buffers.end() || buffer->second.kind != "channel")
        return;
    if (dispatcher)
        if (auto *area = dispatcher->focusedArea(); area)
            if (auto *input = dynamic_cast<Input *>(area->textInputClient());
                input && input->composing())
                return;
    if (topicSource) {
        dismissTopic();
        return;
    }
    if (scene->popupContext())
        scene->popupContext()->closeSelectDropdown();
    topicFocus = dispatcher ? dispatcher->captureTabFocus() : InputDispatcher::TabFocusSnapshot{};
    if (!topicPopover) {
        topicPopover =
            static_cast<TopicPopover *>(scene->addChild(std::make_unique<TopicPopover>()));
        if (dispatcher)
            topicPopover->setInputDispatcher(*dispatcher);
    }
    focus(id, false);
    pane->second.focusComposer = false;
    topicSource = std::pair{id, pane->second.buffer};
    float left = 0, top = 0, right = 0, bottom = 0;
    Node::transformedBounds(&anchor, left, top, right, bottom);
    topicPopover->sync(width, height, scale, motionEnabled());
    topicPopover->show(buffer->second.topic, {left, top, right - left, bottom - top},
                       [this] { dismissTopic(); });
}

void Ui::Impl::dismissTopic(bool restoreFocus) {
    if (!topicSource)
        return;
    bool ownedFocus = false;
    for (Node *node = dispatcher ? dispatcher->focusedArea() : nullptr; node; node = node->parent())
        if (node == topicPopover) {
            ownedFocus = true;
            break;
        }
    retireSubtreePointerCapture(*topicPopover);
    topicPopover->hide();
    topicSource.reset();
    if (dispatcher && restoreFocus && (ownedFocus || !dispatcher->focusedArea()))
        dispatcher->restoreTabFocus(std::move(topicFocus));
}

bool Ui::Impl::statusControlsAvailable() const {
    return !paletteOpen && !jumpOpen && !pickerOpen() && !dialogs->active() && !topicSource &&
           uploadStage == UploadStage::Closed && !media->modalActive();
}

void Ui::Impl::summarizeChat(const Buffer &buffer, std::string_view intent) {
    if (!statusControlsAvailable() || model.activeBuffer != buffer.id ||
        (buffer.kind != "channel" && buffer.kind != "query"))
        return;
    if (chatSummary) {
        if (chatSummary->cancelled)
            model.status = "Cancelling the previous chat summary…";
        else if (chatSummary->buffer != buffer.id)
            model.status = "A summary is already running for " + chatSummary->conversation + ".";
        else {
            dialogs->showChatSummary(chatSummary->conversation, chatSummary->topic);
            if (chatSummary->count)
                dialogs->setChatSummaryMessageCount(*chatSummary->count);
        }
        return;
    }
    if (intent == "summarize-chat" && summaryReadySource == buffer.id) {
        openChatSummaries(true);
        return;
    }
    const auto &settings = model.settings.chatSummary;
    if (settings.command.empty()) {
        dialogs->openSetting("2/chat.summary/section");
        return;
    }
    auto conversation = buffer.target;
    if (const auto network = serverDisplayName(model, buffer.server); !network.empty())
        conversation.append(" · ").append(network);
    if (intent == "choose-summary-topic") {
        dialogs->showChatSummaryTopic(conversation, [this, bufferId = buffer.id](std::string topic) {
            std::string command = "buffer-command:" + bufferId + '\n';
            command.append(summaryTopicCommand).append(topic);
            pending.push_back(std::move(command));
        });
        return;
    }

    const auto topic = intent.starts_with(summaryTopicCommand)
                           ? intent.substr(summaryTopicCommand.size()) : std::string_view{};
    dialogs->showChatSummary(conversation, topic);
    if (!dialogs->chatSummaryOpen())
        return;
    const auto requestId = ++model.chatSummaryRequest;
    chatSummary.emplace(ChatSummaryJob{.id = requestId,
                                       .resetRevision = model.chatSummaryResetRevision,
                                       .buffer = buffer.id,
                                       .conversation = std::move(conversation),
                                       .topic = std::string(topic),
                                       .history = settings,
                                       .count = {},
                                       .agent = {}});
    model.actions.push_back({"chat-summary-history", buffer.id,
                             std::to_string(settings.messageCount), {}, requestId});
}

void Ui::Impl::openChatSummaries(bool newest) {
    summaryReadySource.clear();
    if (model.buffers.contains(ChatSummariesBufferId)) {
        changeBuffer(ChatSummariesBufferId);
        if (newest)
            if (const auto *pane = activePaneView(); pane && pane->summaryPane)
                pane->summaryPane->showNewest();
    } else {
        queue(model, "show-chat-summaries");
    }
}

void Ui::Impl::cancelChatSummary() {
    if (!chatSummary)
        return;
    if (chatSummary->agent) {
        chatSummary->cancelled = true;
        chatSummary->agent->cancel();
    } else {
        chatSummary.reset();
    }
}

void Ui::Impl::pollChatSummary() {
    const auto fail = [this](std::string error) {
        if (dialogs->chatSummaryOpen())
            dialogs->failChatSummary(std::move(error));
        else
            model.status = "Chat summary for " + chatSummary->conversation + ": " + error;
        chatSummary.reset();
    };
    if (auto history = std::exchange(model.chatSummaryHistory, std::nullopt);
        history && chatSummary && chatSummary->history && history->requestId == chatSummary->id) {
        if (!history->error.empty()) {
            fail(std::move(history->error));
            return;
        }
        if (history->messages.empty()) {
            fail("No eligible retained messages to summarize.");
            return;
        }
        chatSummary->count = history->messages.size();
        dialogs->setChatSummaryMessageCount(*chatSummary->count);
        auto settings = std::move(*chatSummary->history);
        chatSummary->history.reset();
        chatSummary->agent = std::make_unique<ChatSummaryRequest>(
            std::move(settings.command), std::move(settings.model), std::move(history->messages),
            std::move(settings.workDirectory), chatSummary->topic);
    }
    if (!chatSummary || !chatSummary->agent)
        return;
    auto result = chatSummary->agent->takeResult();
    if (!result)
        return;
    if (chatSummary->cancelled) {
        chatSummary.reset();
        return;
    }
    if (!result->error.empty()) {
        fail(std::move(result->error));
        return;
    }
    const bool show = dialogs->chatSummaryOpen();
    if (!show) {
        summaryReadySource = chatSummary->buffer;
        model.status = "Summary ready for " + chatSummary->conversation + ". Open Chat Summaries.";
    }
    model.actions.push_back({"save-chat-summary", std::move(chatSummary->buffer),
                             std::move(result->text), std::move(chatSummary->conversation),
                             chatSummary->resetRevision});
    chatSummary.reset();
    if (show) {
        dialogs->dismiss();
        openChatSummaries(true);
    }
}

void Ui::Impl::runFurnace(FurnaceGame game, std::string_view boundBuffer) {
    const auto selected = views.find(workspace.focused);
    if (selected == views.end() || !dispatcher || !windowActive || !statusControlsAvailable())
        return;
    auto &pane = *selected->second;
    const auto buffer = model.buffers.find(pane.pane.buffer);
    if (buffer == model.buffers.end() || buffer->second.kind != "channel" ||
        buffer->second.archived || !pane.visible() || !pane.transcript->visible()) {
        model.status = "Open a channel to play";
        return;
    }
    if (!boundBuffer.empty() && boundBuffer != pane.pane.buffer)
        return;
    if (auto *current = pane.transcript->gameSurface();
        game == FurnaceGame::Aquarium && current && current->playing() && !current->actionGame()) {
        dispatcher->setFocus(current->inputArea());
        return;
    }
    pauseFurnace();
    retireSubtreePointerCapture(*pane.transcript);
    if (pane.transcript->startGame(game)) {
        pane.withRide([&](auto &ride) { pane.closeRide(&ride); });
        pane.syncGameChrome();
        pane.pane.focusComposer = false;
        dispatcher->setFocus(pane.transcript->gameSurface()->inputArea());
    } else {
        model.status = "Make the channel pane larger to play";
    }
}
void Ui::Impl::runRide(std::string_view game, std::string_view boundBuffer) {
    auto *view = activePaneView();
    if (!view || !dispatcher || !windowActive || !statusControlsAvailable() || editors.composing())
        return;
    if (!boundBuffer.empty() && boundBuffer != view->pane.buffer)
        return;
    const bool isBmx = game == "bmx", isDoom = game == "doom";
    const auto buffer = model.buffers.find(view->pane.buffer);
    if (buffer == model.buffers.end() || !view->visible() || !view->transcript->visible() ||
        (isDoom ? !doomBufferEligible(buffer->second)
                : buffer->second.kind != "channel" || buffer->second.archived)) {
        model.status = isDoom  ? "Open an IRC channel or direct message to play"
                       : isBmx ? "Open a channel to ride Signal Ridge"
                               : "Open a channel to ride the halfpipe";
        return;
    }
    if ((isDoom ? view->doomHeight : isBmx ? view->bmxHeight : view->halfpipeHeight) <= 0) {
        model.status = isDoom  ? "Make the conversation pane larger to play Doom"
                       : isBmx ? "Make the channel pane larger to ride Signal Ridge"
                               : "Make the channel pane larger to ride the halfpipe";
        return;
    }
    if (auto *current = activeFurnace(); isDoom && current && current->actionGame())
        current->shelve();
    else
        pauseFurnace();
    view->transcript->cancelAutoscroll();
    retireSubtreePointerCapture(*view->transcript);
    view->pane.focusComposer = false;
    if (isDoom) {
        view->closeRide(view->halfpipe);
        view->closeRide(view->bmx);
        dispatcher->setFocus(
            view->openRide(&PaneView::doom, game, doomNicknames(model, buffer->second)).field());
    } else if (isBmx) {
        view->closeRide(view->doom);
        view->closeRide(view->halfpipe);
        dispatcher->setFocus(view->openRide(&PaneView::bmx, game).field());
    } else {
        view->closeRide(view->doom);
        view->closeRide(view->bmx);
        dispatcher->setFocus(view->openRide(&PaneView::halfpipe, game).field());
    }
}
void Ui::Impl::run(std::string command, std::optional<InputArea::PointerData> pointer) {
    if (command.empty())
        return;
    if (command.starts_with(summaryCountCommand)) {
        if (!statusControlsAvailable())
            return;
        const auto value = std::string_view(command).substr(summaryCountCommand.size());
        if (value == "custom") {
            dialogs->openSetting("2/chat.summary/label:Messages to summarize");
            return;
        }
        int count = 0;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), count);
        auto &current = model.settings.chatSummary.messageCount;
        if (error == std::errc{} && end == value.data() + value.size() && count != current &&
            count >= ChatSummarySettings::minMessages && count <= ChatSummarySettings::maxMessages) {
            current = count;
            queue(model, "save");
        }
        return;
    }
    if (command.starts_with('/')) {
        const auto route = std::string_view(command).substr(1);
        const auto split = route.find('\n');
        if (const auto local = localGameCommand(route.substr(0, split)); !local.empty()) {
            const auto buffer = split == route.npos ? std::string_view{} : route.substr(split + 1);
            if (local == "halfpipe" || local == "bmx" || local == "doom") {
                runRide(local, buffer);
                return;
            }
            const auto mode = local == "aquarium"     ? FurnaceGame::Aquarium
                              : local == "fuse-climb" ? FurnaceGame::FuseClimb
                              : local == "fuse-jump"  ? FurnaceGame::FuseJump
                                                      : FurnaceGame::Breakout;
            runFurnace(mode, buffer);
            return;
        }
    }
    if (command.starts_with("review-certificate:")) {
        if (statusControlsAvailable())
            dialogs->open(command);
        return;
    }
    if (command.starts_with("sidebar-category-create:") ||
        command.starts_with("sidebar-category-rename:")) {
        dialogs->open(command);
        return;
    }
    if (command.starts_with("status-")) {
        if (!statusControlsAvailable())
            return;
        const std::string_view route(command);
        if (route == "status-cancel-chord") {
            chord.clear();
            if (dispatcher && dispatcher->focusedArea() &&
                dispatcher->focusedArea()->tabFocusKey() == "status-chord")
                focus(workspace.focused);
        } else if (route.starts_with("status-details:")) {
            dialogs->open(route);
        } else if (route.starts_with("status-nick:")) {
            const auto origin = route.substr(std::string_view("status-nick:").size());
            if (auto pane = workspace.panes.find(workspace.focused);
                pane != workspace.panes.end() && pane->second.buffer == origin &&
                model.activeBuffer == origin)
                    editors.execute("prefill-command:/nick", pane->second);
        } else {
            const auto separator = route.find(':');
            if (separator == std::string_view::npos)
                return;
            const auto action = route.substr(0, separator);
            const auto server = route.substr(separator + 1);
            if (action == "status-network" && server.empty()) {
                dialogs->open("networks");
            } else if (std::any_of(model.servers.begin(), model.servers.end(),
                                   [&](const auto &profile) { return profile.name == server; })) {
                if (action == "status-network")
                    dialogs->open("server:" + std::string(server));
                else if (action == "status-connect" || action == "status-disconnect")
                    queue(model, std::string(action.substr(7)), {}, std::string(server));
            }
        }
        return;
    }
    for (const auto &[id, view] : views)
        view->transcript->cancelAutoscroll();
    chord.clear();
    if (command.starts_with('/') && bindingCommands().contains(command)) {
        if (dialogs->active() || uploadStage != UploadStage::Closed)
            return;
        if (const auto pane = workspace.panes.find(workspace.focused);
            pane != workspace.panes.end())
            editors.execute("prefill-command:" + command, pane->second);
        return;
    }
    if (command == "show-chat-summaries") {
        if (statusControlsAvailable())
            openChatSummaries();
        return;
    }
    if (command == "direct-transfers") {
        if (uploadStage == UploadStage::Closed && !media->modalActive())
            dialogs->open("dcc");
        return;
    }
    if (command.starts_with("upload-")) {
        observeLocalResets();
        uploadAction(command);
        return;
    }
    if (command == "settings-uploads" || command == "settings-data") {
        dialogs->open(command);
        return;
    }
    if (command == "open-server-log" || command.starts_with("open-server-log:")) {
        const auto current = model.buffers.find(model.activeBuffer);
        const std::string_view server =
            command.starts_with("open-server-log:") ? std::string_view(command).substr(16)
            : current != model.buffers.end() && !current->second.server.empty()
                ? std::string_view(current->second.server)
                : std::string_view(selectedServer);
        if (!server.empty()) {
            if (!model.onboardingNetwork.empty() &&
                (server == model.onboardingNetwork ||
                 std::any_of(model.servers.begin(), model.servers.end(), [&](const auto &profile) {
                     return profile.name == server && profile.sojuParent == model.onboardingNetwork;
                 })))
                model.onboardingNetwork.clear();
            queue(model, "open-server-log", std::string(server));
        }
        return;
    }
    if (command.starts_with("soju-group-toggle:")) {
        const auto parent = command.substr(18);
        const auto profile =
            std::find_if(model.servers.begin(), model.servers.end(), [&](const auto &server) {
                return server.name == parent && server.sojuAccount;
            });
        if (profile != model.servers.end()) {
            auto &intent = model.settings.workspace["soju-group:" + parent];
            intent = intent == "collapsed" ? "expanded" : "collapsed";
            queue(model, "save");
        }
        return;
    }
    if (command == "global-mentions") {
        if (model.buffers.contains(GlobalMentionsBufferId))
            changeBuffer(GlobalMentionsBufferId);
        else
            queue(model, "global-mentions");
        return;
    }
    if (command == "bookmarks") {
        if (model.buffers.contains(BookmarksBufferId))
            changeBuffer(BookmarksBufferId);
        else
            queue(model, "bookmarks");
        return;
    }
    for (const auto &[route, dialog] :
         {std::pair{"soju-manage:", "manage-soju:"}, std::pair{"soju-add:", "add-soju-network:"},
          std::pair{"soju-edit:", "edit-soju-network:"},
          std::pair{"soju-delete:", "delete-soju-network:"}}) {
        if (command.starts_with(route)) {
            dialogs->open(std::string(dialog) + command.substr(std::string_view(route).size()));
            return;
        }
    }
    if (messageCommand(command))
        return;
    if (command == "insert-text") {
        showInsertText(workspace.focused, model.activeBuffer);
        return;
    }
    if (command.starts_with("insert-text:")) {
        constexpr std::size_t prefix = std::string_view("insert-text:").size();
        if (const auto split = command.find('\n', prefix); split != std::string::npos) {
            std::uint64_t pane = 0;
            const auto [end, error] =
                std::from_chars(command.data() + prefix, command.data() + split, pane);
            if (error == std::errc{} && end == command.data() + split)
                showInsertText(pane, command.substr(split + 1));
        }
        return;
    }
    if ((command == "backward-char" || command == "forward-char" ||
         command == "beginning-of-line" || command == "end-of-line") &&
        !jumpOpen && !paletteOpen && !pickerOpen() && !dialogs->active() &&
        transcriptOwnsFocus()) {
        if (const auto view = views.find(workspace.focused);
            view != views.end() && view->second->transcript->keyboardTextSelection()) {
            view->second->transcript->textSelectionCommand(command);
            return;
        }
    }
    if (command == "scroll-up" || command == "scroll-down") {
        if (!jumpOpen && !paletteOpen && !pickerOpen() && !dialogs->active())
            if (const auto view = views.find(workspace.focused); view != views.end())
                view->second->transcript->scrollHalfPage(command == "scroll-up" ? -1 : 1);
        return;
    }
    if (command == "beginning-of-buffer" || command == "end-of-buffer") {
        if (!jumpOpen && !paletteOpen && !pickerOpen() && !dialogs->active())
            if (const auto view = views.find(workspace.focused); view != views.end())
                view->second->transcript->scrollToBoundary(command == "end-of-buffer");
        return;
    }
    if (command == "copy-region") {
        if (!jumpOpen && !paletteOpen && !pickerOpen() && !dialogs->active() &&
            (transcriptOwnsFocus() ||
             (dispatcher && editors.ownsFocus(dispatcher->focusedArea())))) {
            if (const auto view = views.find(workspace.focused); view != views.end()) {
                if (view->second->transcript->copySelection())
                    return;
                if (transcriptOwnsFocus()) {
                    view->second->transcript->copySelectedMessage();
                    return;
                }
            }
        }
        if (!dispatcher || !editors.ownsFocus(dispatcher->focusedArea()))
            return;
    }
    if ((command == "cycle-spelling" || command == "complete") &&
        (jumpOpen || paletteOpen || pickerOpen() || dialogs->active() ||
         (dispatcher && !editors.ownsFocus(dispatcher->focusedArea()))))
        return;
    const bool insertNick = command.starts_with("insert-nick:");
    if (insertNick || command.starts_with("buffer-command:")) {
        const std::size_t prefix = insertNick ? 12 : 15;
        const auto split = command.find('\n', prefix);
        if (split == std::string::npos || split + 1 == command.size())
            return;
        const auto buffer = command.substr(prefix, split - prefix);
        const auto source = model.buffers.find(buffer);
        if (source == model.buffers.end())
            return;
        const auto action = std::string_view(command).substr(split + 1);
        if (!insertNick && (action == "summarize-chat" || action == "choose-summary-topic" ||
                            action.starts_with(summaryTopicCommand))) {
            summarizeChat(source->second, action);
            return;
        }
        if (!insertNick &&
            (action == "mention-older" || action == "mention-newer" || action == "mention-read")) {
            const auto view = views.find(workspace.focused);
            if (view != views.end() && view->second->pane.buffer == buffer)
                view->second->transcript->activateMention(action == "mention-older"   ? -1
                                                          : action == "mention-newer" ? 1
                                                                                      : 0);
            return;
        }
        if (!insertNick && std::string_view(command).substr(split + 1) == "channel-tools") {
            queue(model, "channel-tools-open", buffer);
            return;
        }
        if (!insertNick && std::string_view(command).substr(split + 1) == "channel-directory") {
            queue(model, "command", buffer, "/list");
            return;
        }
        if (!insertNick && chatControl(std::string_view(command).substr(split + 1), buffer))
            return;
        const auto current = workspace.panes.find(workspace.focused);
        const bool preservePanelFocus =
            !insertNick && std::string_view(command).substr(split + 1) == "toggle-people" &&
            current != workspace.panes.end() && current->second.buffer == buffer &&
            model.activeBuffer == buffer;
        const auto pane = preservePanelFocus ? workspace.focused : workspace.open(buffer);
        if (!preservePanelFocus)
            focus(pane);
        command.erase(0, split + 1);
        if (insertNick) {
            editors.execute("insert-nick:" + command, workspace.panes.at(pane));
            return;
        }
    }
    if (command == "channel-tools") {
        const auto buffer = model.buffers.find(model.activeBuffer);
        if (buffer != model.buffers.end() && buffer->second.kind == "channel")
            queue(model, "channel-tools-open", buffer->first);
        return;
    }
    if (chatControl(command, model.activeBuffer))
        return;
    if (command.starts_with("nick-color "))
        command = "nick-color:" + command.substr(11);
    if (command.starts_with("buffer:")) {
        changeBuffer(command.substr(7));
        return;
    }
    if (command == "conversation-back" || command == "conversation-forward") {
        if (const auto pane = workspace.navigateHistory(command == "conversation-forward"))
            focus(*pane);
        return;
    }
    if (command == "next-activity") {
        if (const auto pane = workspace.navigateActivity())
            focus(*pane);
        return;
    }
    if (command.starts_with("select-server:")) {
        selectServer(std::string_view(command).substr(14));
        return;
    }
    if (command.starts_with("nick:")) {
        const auto split = command.find('\n', 5);
        if (split != std::string::npos)
            nickMenu(std::string_view(command).substr(5, split - 5),
                     std::string_view(command).substr(split + 1), std::move(pointer));
        return;
    }
    if (command.starts_with("nick-action:")) {
        const auto a = command.find('\n', 12),
                   b = a == std::string::npos ? a : command.find('\n', a + 1);
        if (a == std::string::npos || b == std::string::npos)
            return;
        const std::string buffer = command.substr(12, a - 12),
                          nick = command.substr(a + 1, b - a - 1), action = command.substr(b + 1);
        if (!model.buffers.contains(buffer))
            return;
        if (action.starts_with("moderate:")) {
            dialogs->moderate(buffer, nick, std::string_view(action).substr(9));
            return;
        }
        if (action == "query" || action == "whois")
            queue(model, action, buffer, nick);
        else if (action == "friend") {
            auto &friends = model.settings.friends;
            const auto &server = model.buffers.at(buffer).server;
            if (isFriend(model, server, nick)) {
                const auto mapping = foolCaseMapping(model, server);
                std::erase_if(friends, [&](const auto &entry) {
                    return irc::casefoldEqual(entry, nick, mapping);
                });
            } else
                friends.insert(nick);
            queue(model, "save");
        } else if (action.starts_with("fool-all:") || action.starts_with("fool-network:")) {
            const auto &server = model.buffers.at(buffer).server;
            if (server.empty() || !irc::validNickname(nick))
                return;
            const bool all = action.starts_with("fool-all:");
            const auto *rule = findFoolRule(model, server, nick);
            if (all && (!rule || !rule->server.empty()))
                return;
            if (!all && rule && rule->server.empty())
                rule = nullptr;
            const auto choice = std::string_view(action).substr(action.find(':') + 1);
            if (choice == "remove" && rule) {
                auto &rules = model.settings.foolRules;
                rules.erase(rules.begin() + (rule - rules.data()));
            } else if (choice == "default" ||
                       (choice.size() == 1 && choice[0] >= '0' && choice[0] <= '3')) {
                const auto display = choice == "default"
                                         ? std::nullopt
                                         : std::optional(FoolDisplay(choice[0] - '0'));
                setFoolRule(model,
                            {rule ? rule->nick : nick, all ? std::string{} : server, display});
            } else
                return;
            if (reactionTarget)
                finishPicker();
            queue(model, "save");
        } else if (action == "palette") {
            model.settings.nickColors.erase(nick);
            queue(model, "save");
        }
        return;
    }
    if (command == "persist") {
        observeLocalResets();
        workspace.persist();
        persistShell();
        return;
    }
    if (command == "settings" && dialogs->settingsOpen()) {
        dialogs->dismiss();
        return;
    }
    if (command == "switch-buffer" || command == "execute-command") {
        showPalette(command == "execute-command");
        return;
    }
    if (command == "jump-channel") {
        startJump();
        return;
    }
    if (command == "toggle-networks") {
        if (widthDrag)
            retirePointerCapture();
        workspace.serverRailVisible = !workspace.serverRailVisible;
        if (!workspace.serverRailVisible)
            retirePanel(*rail, networksButton, true);
        animatePanelToggle = true;
        updateRegularPanelModes();
        queue(model, "save");
        return;
    }
    if (command == "toggle-navigation") {
        if (widthDrag)
            retirePointerCapture();
        if (jumpOpen)
            finishJump(false);
        updateRegularPanelModes();
        workspace.navigationMode =
            nextSidebarChoice(workspace.navigationMode, navigationRegularMode);
        animatePanelToggle = true;
        updateRegularPanelModes();
        queue(model, "save");
    } else if (command == "toggle-people") {
        if (widthDrag)
            retirePointerCapture();
        if (jumpOpen)
            finishJump(false);
        updateRegularPanelModes();
        model.settings.peopleMode = nextSidebarChoice(model.settings.peopleMode, peopleRegularMode);
        animatePanelToggle = true;
        updateRegularPanelModes();
        queue(model, "save");
    } else if (command == "cancel") {
        model.status.clear();
        if (topicSource) {
            dismissTopic();
            return;
        }
        if (widthDrag)
            retirePointerCapture();
        if (jumpOpen) {
            finishJump(false);
            return;
        }
        if (scene->popupContext())
            scene->popupContext()->closeSelectDropdown();
        if (pickerOpen()) {
            finishPicker();
            return;
        }
        if (!paletteOpen && !dialogs->active() && transcriptOwnsFocus()) {
            views.at(workspace.focused)->transcript->clearTextSelection();
            focus(workspace.focused);
            editors.sync();
            return;
        }
        if (paletteOpen)
            dismissPalette();
        dialogs->dismiss();
        composerEdited(workspace.focused);
        if (auto found = workspace.panes.find(workspace.focused); found != workspace.panes.end()) {
            editors.execute("cancel", found->second);
            found->second.reply.clear();
            found->second.focusComposer = true;
        }
    } else if (command == "settings" || command == "search" || command == "add-server" ||
               command == "global-search" || command == "activity-filter" ||
               command == "add-soju-account" || command == "first-run" ||
               command == "clear-history" || command == "config-error" ||
               command == "manage-networks" || command.starts_with("server:") ||
               command.starts_with("nick-color:")) {
        if (paletteOpen)
            dismissPalette();
        dialogs->open(command == "manage-networks" ? "networks" : command);
        for (auto &[id, pane] : workspace.panes)
            pane.focusComposer = false;
    } else if (command == "connect" || command == "disconnect") {
        if (model.servers.empty())
            dialogs->open("add-server");
        else
            queue(model, command, model.activeBuffer);
    } else if (command == "load-history")
        queue(model, "history", model.activeBuffer);
    else if (command == "mark-read")
        queue(model, "read", model.activeBuffer);
    else if (command == "mark-all-read")
        queue(model, "read-all");
    else if (command == "close-buffer") {
        if (const auto buffer = model.buffers.find(model.activeBuffer);
            buffer != model.buffers.end() && buffer->second.kind != "server")
            queue(model, "close_buffer", model.activeBuffer);
    } else if (command == "quit")
        queue(model, "quit");
    else if (command == "restart") {
        if (window.restart)
            window.restart();
    } else if (command.starts_with("message-style:")) {
        const auto buffer = model.buffers.find(model.activeBuffer);
        if (buffer != model.buffers.end() &&
            (buffer->second.kind == "channel" || buffer->second.kind == "query")) {
            auto &layouts = model.settings.messageLayouts;
            if (command == "message-style:default")
                layouts.erase(buffer->first);
            else if (command == "message-style:bubbles")
                layouts[buffer->first] = MessageLayout::Bubbles;
            else if (command == "message-style:irc")
                layouts[buffer->first] = MessageLayout::Irc;
            else if (command == "message-style:stacked")
                layouts[buffer->first] = MessageLayout::Stacked;
            else
                return;
            queue(model, "save");
        }
    } else if (command.starts_with("presence:")) {
        const auto buffer = model.buffers.find(model.activeBuffer);
        if (buffer == model.buffers.end() ||
            (buffer->second.kind != "channel" && buffer->second.kind != "query"))
            return;
        const auto value = command.substr(9);
        if (value == "global") {
            if (model.settings.channelPresence.contains(buffer->second.target))
                model.settings.channelPresence[model.activeBuffer] = PresenceMode::Global;
            else
                model.settings.channelPresence.erase(model.activeBuffer);
        } else if (value == "all" || value == "smart" || value == "hidden")
            model.settings.channelPresence[model.activeBuffer] = value == "all" ? PresenceMode::All
                                                                 : value == "smart"
                                                                     ? PresenceMode::Smart
                                                                     : PresenceMode::Hidden;
        queue(model, "save");
    } else if (command == "topic") {
        const auto buffer = model.buffers.find(model.activeBuffer);
        if (buffer != model.buffers.end()) {
            model.status = (buffer->second.kind == "server" ? std::string("Server log")
                                                            : buffer->second.target) +
                           " · " + std::string(serverDisplayName(model, buffer->second.server)) +
                           "\n" + buffer->second.topic;
            dialogs->open("topic");
        }
    } else if (auto found = workspace.panes.find(workspace.focused);
               found != workspace.panes.end()) {
        if (!editors.execute(command, found->second))
            model.status = "Unknown command: " + command;
    }
    if (workspace.panes.contains(workspace.focused))
        model.activeBuffer = workspace.panes.at(workspace.focused).buffer;
}

void Ui::Impl::pruneViews() {
    for (auto it = views.begin(); it != views.end();) {
        if (!workspace.panes.contains(it->first)) {
            media->invalidate();
            media->setAudioDock(nullptr);
            scene->removeChild(it->second);
            it = views.erase(it);
        } else
            ++it;
    }
}
void Ui::Impl::syncViews() {
    pruneViews();
    for (auto &[id, pane] : workspace.panes)
        if (!views.contains(id)) {
            const bool focusComposer = pane.focusComposer;
            // Native focus callbacks need the view attached and registered before they run.
            pane.focusComposer = false;
            auto view = std::make_unique<PaneView>(*this, pane);
            views[id] = static_cast<PaneView *>(scene->addChild(std::move(view)));
            pane.focusComposer = focusComposer;
        }
    const auto focused = views.find(workspace.focused);
    media->setAudioDock(focused == views.end() ? nullptr : focused->second);
    for (const auto &[id, view] : views)
        view->sync(conversationRect, id == workspace.focused);
}
void Ui::Impl::layoutPanels(WorkspaceRect area, float railWidth, float navigationWidth,
                            float peopleWidth, bool panelResize) {
    const auto [outer, top, shellWidth, contentHeight] = area;
    const bool railVisible = workspace.serverRailVisible;
    const bool navigationVisible = navigationMode != SidebarMode::Hidden;
    const bool peopleVisible = peopleMode != SidebarMode::Hidden;
    const float railGap = railVisible ? outer : 0.f;
    const float navigationGap = navigationVisible ? outer : 0.f;
    const float peopleGap = peopleVisible ? outer : 0.f;
    if (panelResize && (rail->width() != railWidth || sidebar->width() != navigationWidth)) {
        // Only moving effective geometry retires content; the handle keeps its capture.
        for (auto *node :
             {static_cast<Node *>(rail), static_cast<Node *>(sidebar), static_cast<Node *>(people)})
            retireSubtreePointerCapture(*node);
        for (auto &[id, view] : views)
            retireSubtreePointerCapture(*view);
        inputGeometryPending = true;
    }
    const auto retireExpandedControl = [this](Node &control) {
        InputArea *replacement = windowButtons[0];
        if (const auto view = views.find(workspace.focused); dispatcher && view != views.end())
            if (auto *input = dispatcher->firstTabFocusUnder(view->second->composer))
                replacement = input;
        retirePanel(control, replacement, true);
    };
    place(*rail, outer, top, railWidth, contentHeight);
    if (railWidth > 0)
        rail->sync(selectedServer, railWidth, contentHeight, scale);
    rail->setVisible(railVisible);
    rail->setHitTestVisible(railVisible);
    rail->setExcludeSubtreeFromTabOrder(!railVisible);
    const float left = outer + (railWidth + railGap);
    place(*sidebar, left, top, navigationWidth, contentHeight);
    sidebar->sync(selectedServer, lastBuffer, navigationWidth, contentHeight, scale,
                  navigationMode);
    sidebar->setInteractionMode(navigationMode, retireExpandedControl);
    sidebar->setHitTestVisible(navigationVisible);
    sidebar->setExcludeSubtreeFromTabOrder(!navigationVisible);
    const float dividerX = outer + railWidth + (railGap - 1.f) / 2;
    place(*navigationDividers[0], dividerX, top, 1.f, contentHeight);
    navigationDividers[0]->setVisible(railVisible);
    place(*navigationDividers[1], left + navigationWidth + (navigationGap - 1.f) / 2, top, 1.f,
          contentHeight);
    navigationDividers[1]->setVisible(navigationVisible);
    const auto dividerColor = withAlpha(themeColor("outline_variant"), .18f * themeSurfaceAlpha());
    for (std::size_t i = 0; i < navigationDividers.size(); ++i)
        navigationDividers[i]->setFill(
            widthHandles[i]->focused() ? themeForegroundColor("secondary") : dividerColor);
    const bool handlesAvailable = !jumpOpen && !paletteOpen && !pickerOpen() && !dialogs->active();
    const bool railHandleVisible = railVisible && handlesAvailable;
    if (!railHandleVisible && widthHandles[0]->visible())
        retirePanel(*widthHandles[0], networksButton, true);
    widthHandles[0]->setVisible(railHandleVisible);
    widthHandles[0]->setExcludeSubtreeFromTabOrder(!railHandleVisible);
    widthHandles[1]->setVisible(navigationVisible && handlesAvailable);
    const float handleWidth = 8 * scale;
    place(*widthHandles[0], dividerX - handleWidth / 2, top, handleWidth, contentHeight);
    place(*widthHandles[1], left + navigationWidth + navigationGap / 2 - handleWidth / 2, top,
          handleWidth, contentHeight);
    const float chatLeft = left + (navigationWidth + navigationGap);
    const float right = outer + shellWidth - (peopleWidth + peopleGap);
    const float chatWidth = std::max(1.f, right - chatLeft);
    if (conversationRect.x != chatLeft || conversationRect.y != top ||
        conversationRect.width != chatWidth || conversationRect.height != contentHeight) {
        inputGeometryPending = true;
        conversationRect = {chatLeft, top, chatWidth, contentHeight};
    }
    const WorkspaceRect peopleRect{right + peopleGap, top, peopleWidth, contentHeight};
    place(*people, peopleRect);
    people->sync(lastBuffer, peopleWidth, contentHeight, scale, peopleMode);
    people->setInteractionMode(peopleMode, retireExpandedControl);
    people->setHitTestVisible(peopleVisible);
    people->setExcludeSubtreeFromTabOrder(!peopleVisible);
    peopleSurface->setVisible(peopleVisible);
    if (peopleVisible) {
        place(*peopleSurface, peopleRect);
        peopleSurface->setFill(themeSurfaceColor("surface_container_low"));
        peopleSurface->setRadius(themeCornerRadius());
        if (peopleMode == SidebarMode::Compact)
            peopleSurface->setBorder(withAlpha(themeForegroundColor("outline_variant"), .6f),
                                     themeScale());
        else
            peopleSurface->clearBorder();
    }
}

void Ui::Impl::drainPending() {
    while (!pending.empty()) {
        auto command = std::move(pending.front());
        pending.pop_front();
        run(std::move(command));
    }
}
void Ui::Impl::observeLocalResets() {
    if (std::exchange(summaryResetSeen, model.chatSummaryResetRevision) !=
        model.chatSummaryResetRevision) {
        cancelChatSummary();
        summaryReadySource.clear();
        if (dialogs->chatSummaryOpen())
            dialogs->dismiss();
    }
    if (std::exchange(preferencesResetRevision, model.preferencesResetRevision) !=
        model.preferencesResetRevision) {
        if (widthDrag)
            retirePointerCapture();
        workspace.resetPreferences();
        furnace.clear();
        selectedServer.clear();
        lastServerBuffer.clear();
        shellDirty = true;
    }
    if (std::exchange(draftResetRevision, model.draftResetRevision) != model.draftResetRevision) {
        if (textInsertion)
            finishPicker();
        closeUploadMenu();
        uploadOrigin = {};
        if (uploadStage == UploadStage::Choosing) {
            filePicker.cancel();
            uploadStage = UploadStage::Error;
        }
        if (uploadStage != UploadStage::Closed)
            uploadAction("upload-close");
    }
    if (std::exchange(cacheResetRevision, model.cacheResetRevision) != model.cacheResetRevision) {
        media->invalidate();
        mediaChanged();
    }
}

void Ui::Impl::refresh(ShellResize resize) {
    observeLocalResets();
    furnace.validate(model);
    std::string externalActive;
    if (!motionEnabled()) {
        resetPanelOpacity(*palettePanel);
        resetPanelOpacity(*jump);
    }
    if (model.activeBuffer != publishedActive)
        externalActive = model.activeBuffer;
    drainPending();
    if (widthDrag && (jumpOpen || paletteOpen || pickerOpen() || dialogs->active()))
        retirePointerCapture();
    if (!externalActive.empty() && model.buffers.contains(externalActive))
        model.activeBuffer = externalActive;
    workspace.reconcile();
    if (!externalActive.empty() && model.buffers.contains(externalActive)) {
        // Core selection can land after a newer palette interaction; keep its query and focus.
        focus(workspace.open(externalActive), !paletteOpen);
    }
    const float nextScale = ui_logic::userScale(model.settings.scale);
    const bool scaleChanged = scale != nextScale;
    if (scaleChanged) {
        if (widthDrag)
            retirePointerCapture();
        inputGeometryPending = true;
    }
    scale = nextScale;
    place(*scene, 0, 0, width, height);
    place(*backdrop, 0, 0, width, height);
    backdrop->sync();
    // The titlebar and navigation share one material, including when transparency is enabled.
    backdrop->setVisible(true);
    // ponytail: compact windows reclaim padding, never fonts or native hit targets.
    const bool compact = height < 600 * scale || width < 1000 * scale;
    const bool tight = height < 360 * scale;
    const float outer = shellOuterPadding(width, height, scale);
    const float preferredRailWidth = fittedRailWidth(workspace, width, outer, scale);
    const auto avatarBox = serverAvatarBox(76.f * scale, scale);
    const float logoExtent = avatarBox.width;
    const float extent = std::max(32.f, (compact ? 32.f : 34.f) * scale);
    const float gap = 6 * scale;
    const float titlePadding = (tight ? 2.f : compact ? 2.5f : 3.5f) * scale;
    const float titleHeight = std::max(extent, logoExtent) + 2 * titlePadding;
    place(*topbarDivider, 0, titleHeight - 1.f, width, 1.f);
    const auto chromeDivider = withAlpha(themeColor("outline_variant"), .25f * themeSurfaceAlpha());
    topbarDivider->setFill(chromeDivider);
    foldReadAll = width < 760 * scale;
    int unread = 0;
    for (const auto &[id, buffer] : model.buffers)
        if (isUnreadChat(buffer))
            unread += buffer.unread;
    const bool showReadAll = !foldReadAll && unread > 0;
    const std::size_t controlCount = windowButtons.size() + 2 + (showReadAll ? 1 : 0);
    const float controls = controlCount * extent + (controlCount - 1) * gap;
    const float controlsLeft = width - outer - controls;
    const float titleLeft = outer + logoExtent + gap;
    const auto placeTitleControl = [](Node &node, float x, float y, float h) {
        node.setPosition(x, y);
        node.setSize(node.width(), h);
    };
    place(*logo, outer, (titleHeight - logoExtent) / 2, logoExtent, logoExtent);
    placeTitleControl(*applicationMenu, outer, (titleHeight - extent) / 2, extent);
    titleMove->setSize(titleMove->width(), titleHeight);
    // The rounded body spans approximately y=340..1074 in the 1254px master; exclude collar,
    // fuse, spark and tail.
    constexpr float logoBodyCenter = 707.f / 1254.f;
    placeTitleControl(*titleRow, titleLeft, logoExtent * (logoBodyCenter - .5f), titleHeight);
    if (title->font().family != themeUiFont().family)
        title->setFontFamily(themeUiFont().family);
    title->setFontSize(16 * scale);
    if (title->font().features != themeUiFont().features)
        title->setFontFeatures(themeUiFont().features);
    title->setColor(themePairedForeground(
        themeForegroundColor("background"),
        themeForegroundColor(
            applicationMenu->focused() || applicationMenu->hovered() ? "secondary" : "primary")));
    if (savedUnread != unread) {
        title->setText("BlastIRC ▾" + (unread ? " · " + std::to_string(unread) + " unread" : ""));
        savedUnread = unread;
    }
    const auto updateTopbarHint = [this](IconButton &button, std::size_t index, const char *label,
                                         const char *command) {
        const auto binding = model.settings.bindings.find(command);
        const std::string_view value =
            binding == model.settings.bindings.end() ? std::string_view{} : binding->second;
        if (windowBindings[index] != value) {
            windowBindings[index] = value;
            button.hint(commandLabel(model, label, command));
        }
    };
    updateTopbarHint(*networksButton, 2, "Toggle Networks", "toggle-networks");
    networksButton->selected(workspace.serverRailVisible);
    updateTopbarHint(*mentionsButton, 3, "Mentions — all networks", "global-mentions");
    updateTopbarHint(*windowButtons[2], 4, "Settings", "settings");
    mentionsButton->selected(model.activeBuffer == GlobalMentionsBufferId);
    if (!showReadAll && readAllButton->visible())
        retirePanel(*readAllButton, applicationMenu, true);
    readAllButton->setVisible(showReadAll);
    readAllButton->setEnabled(showReadAll);
    readAllButton->setExcludeSubtreeFromTabOrder(!showReadAll);
    std::size_t controlIndex = 0;
    for (auto *button : {networksButton, mentionsButton, readAllButton}) {
        if (button == readAllButton && !showReadAll)
            continue;
        place(*button, controlsLeft + controlIndex++ * (extent + gap), (titleHeight - extent) / 2,
              extent, extent);
        button->sync(scale, motionEnabled());
    }
    for (std::size_t i = 0; i < windowButtons.size(); ++i) {
        place(*windowButtons[i], controlsLeft + (controlIndex + i) * (extent + gap),
              (titleHeight - extent) / 2, extent, extent);
        if (i != 0)
            windowButtons[i]->sync(scale, motionEnabled());
    }
    const auto commandBinding = model.settings.bindings.find("execute-command");
    const std::string_view commandValue = commandBinding == model.settings.bindings.end()
                                              ? std::string_view{}
                                              : commandBinding->second;
    if (windowBindings[1] != commandValue) {
        windowBindings[1] = commandValue;
        windowButtons[1]->hint(commandLabel(model, "Find Anything", "execute-command"));
    }
    const auto focused = workspace.panes.find(workspace.focused);
    const auto buffer = focused == workspace.panes.end()
                            ? model.buffers.end()
                            : model.buffers.find(focused->second.buffer);
    const bool channel = buffer != model.buffers.end() && buffer->second.kind == "channel";
    lastBuffer = focused == workspace.panes.end() ? "" : focused->second.buffer;
    const bool knownServer =
        (buffer != model.buffers.end() && buffer->second.server == selectedServer) ||
        model.networks.contains(selectedServer) ||
        std::any_of(model.servers.begin(), model.servers.end(),
                    [&](const auto &server) { return server.name == selectedServer; });
    if (!knownServer && !selectedServer.empty()) {
        selectedServer.clear();
        shellDirty = true;
    }
    if (selectedServer.empty()) {
        if (buffer != model.buffers.end()) {
            selectedServer = buffer->second.server;
            shellDirty = true;
        } else if (!model.servers.empty()) {
            selectedServer = model.servers.front().name;
            shellDirty = true;
        }
    }
    if (buffer != model.buffers.end()) {
        const auto last = lastServerBuffer.find(buffer->second.server);
        if (last == lastServerBuffer.end() || last->second != buffer->first) {
            lastServerBuffer[buffer->second.server] = buffer->first;
            shellDirty = true;
        }
    }
    shellDirty |= std::erase_if(lastServerBuffer, [&](const auto &entry) {
                      return !model.buffers.contains(entry.second);
                  }) != 0;
    const auto previousNavigation = navigationMode, previousPeople = peopleMode;
    navigationRegularMode = workspace.navigationMode;
    peopleRegularMode = channel ? model.settings.peopleMode : SidebarMode::Hidden;
    constexpr float footerRuleHeight = 1.f;
    const float footerHeight = outer + (tight ? 22.f : compact ? 24.f : 28.f) * scale;
    const float footerTop = height - footerHeight;
    const float footerGap = 4 * scale;
    place(*footerDivider, 0, footerTop, width, footerRuleHeight);
    footerDivider->setFill(chromeDivider);
    const float contentTop = titleHeight + outer;
    const float contentHeight = std::max(1.f, footerTop - footerGap - contentTop);
    const float expandedWidth =
        workspace.channelSidebarWidth().value_or(navigationExpandedExtent) * scale;
    const float compactWidth = compactPanelExtent * scale;
    const float compactNavigationWidth =
        workspace.compactChannelSidebarWidth().value_or(compactPanelExtent) * scale;
    const float expandedPeopleWidth = peopleExpandedExtent * scale;
    const float chatMinimum = minimumChatWidth(scale);
    const float railWidth = workspace.serverRailVisible ? preferredRailWidth : 0.f;
    const float railExtent = workspace.serverRailVisible ? railWidth + outer : 0.f;
    const float remaining = std::max(1.f, width - 2 * outer - railExtent);
    const auto regularModes =
        fitSidebarModes(navigationRegularMode, peopleRegularMode, remaining, outer, scale,
                        chatMinimum, expandedWidth, compactNavigationWidth);
    navigationRegularMode = regularModes.first;
    peopleRegularMode = regularModes.second;
    if (jumpOpen && (selectedServer != jumpServer || dialogs->active() || paletteOpen)) {
        finishJump(false);
        completeJumpRestore();
    } else if (jumpOpen && jump->prune(model, jumpServer))
        updateJumpCandidates();
    navigationMode = jumpOpen && navigationRegularMode == SidebarMode::Hidden
                         ? SidebarMode::Compact
                         : navigationRegularMode;
    peopleMode = peopleRegularMode;
    if (navigationMode != navigationRegularMode)
        peopleMode = fitSidebarModes(navigationMode, peopleRegularMode, remaining, outer, scale,
                                     chatMinimum, expandedWidth, compactNavigationWidth)
                         .second;
    const bool navigationChanged = previousNavigation != navigationMode;
    const bool peopleChanged = previousPeople != peopleMode;
    if (widthDrag && (navigationChanged || peopleChanged))
        retirePointerCapture();
    if (navigationChanged)
        retirePanel(*sidebar, windowButtons[0], navigationMode == SidebarMode::Hidden);
    if (peopleChanged) {
        InputArea *replacement = nullptr;
        if (const auto view = views.find(workspace.focused); dispatcher && view != views.end())
            replacement = dispatcher->firstTabFocusUnder(view->second->titleLine);
        retirePanel(*people, replacement, peopleMode == SidebarMode::Hidden);
    }
    const bool settlePanels = resize != ShellResize::None || scaleChanged || jumpOpen ||
                              !motionEnabled() || !MotionService::instance().enabled();
    const bool fadePanels = std::exchange(animatePanelToggle, false) && !settlePanels;
    // Only opacity animates; panels and the transcript get their final geometry this refresh.
    const auto transition = [&](Node &panel, bool changed, bool visible) {
        if (changed && visible && fadePanels)
            openPanel(panel);
        else if (changed || (settlePanels && panel.opacity() != 1.f))
            resetPanelOpacity(panel);
    };
    transition(*rail, workspace.serverRailVisible != rail->visible(), workspace.serverRailVisible);
    transition(*sidebar, navigationChanged, navigationMode != SidebarMode::Hidden);
    transition(*people, peopleChanged, peopleMode != SidebarMode::Hidden);
    const float navigationWidth = panelWidth(navigationMode, expandedWidth, compactNavigationWidth);
    const float peopleWidth = panelWidth(peopleMode, expandedPeopleWidth, compactWidth);
    layoutPanels({outer, contentTop, width - 2 * outer, contentHeight}, railWidth, navigationWidth,
                 peopleWidth, resize == ShellResize::Panel);
    const auto navigationBinding = model.settings.bindings.find("toggle-navigation");
    const std::string_view navigationValue = navigationBinding == model.settings.bindings.end()
                                                 ? std::string_view{}
                                                 : navigationBinding->second;
    if (windowBindings[0] != navigationValue ||
        navigationHintPreferred != workspace.navigationMode ||
        navigationHintEffective != navigationRegularMode) {
        windowBindings[0] = navigationValue;
        navigationHintPreferred = workspace.navigationMode;
        navigationHintEffective = navigationRegularMode;
        windowButtons[0]->hint(commandLabel(
            model,
            sidebarModeToggleLabel("Channels", workspace.navigationMode, navigationRegularMode),
            "toggle-navigation"));
    }
    windowButtons[0]->selected(navigationRegularMode != SidebarMode::Hidden);
    windowButtons[0]->sync(scale, motionEnabled());
    if (dccOpenRequest != model.dcc.openRequest && statusControlsAvailable()) {
        dccOpenRequest = model.dcc.openRequest;
        dialogs->open("dcc-request");
    }
    dialogs->sync(width, height, scale);
    if (picker)
        picker->sync(width, height, scale, motionEnabled());
    if (topicSource) {
        const auto pane = workspace.panes.find(topicSource->first);
        const auto buffer = model.buffers.find(topicSource->second);
        if (pane == workspace.panes.end() || pane->second.buffer != topicSource->second ||
            buffer == model.buffers.end() || buffer->second.kind != "channel" ||
            workspace.focused != topicSource->first || paletteOpen || jumpOpen || pickerOpen() ||
            dialogs->active() || media->modalActive()) {
            dismissTopic(false);
        } else {
            pane->second.focusComposer = false;
            topicPopover->sync(width, height, scale, motionEnabled());
            if (topicPopover->topicInput().value() != buffer->second.topic)
                topicPopover->topicInput().setValue(buffer->second.topic);
        }
    }
    if (mediaBuffer != model.activeBuffer || mediaFoolRules != model.settings.foolRules ||
        mediaFoolDisplay != model.settings.foolDisplay ||
        mediaBufferFools != model.settings.bufferFools) {
        media->invalidate();
        mediaBuffer = model.activeBuffer;
        mediaFoolRules = model.settings.foolRules;
        mediaFoolDisplay = model.settings.foolDisplay;
        mediaBufferFools = model.settings.bufferFools;
    }
    syncViews();
    const auto &jumpRequest = model.pendingSourceJump;
    if (jumpRequest.revision != sourceJumpRevision && !jumpRequest.buffer.empty()) {
        const auto pane = workspace.panes.find(workspace.focused);
        if (pane != workspace.panes.end() && pane->second.buffer == jumpRequest.buffer)
            if (const auto view = views.find(pane->first); view != views.end()) {
                view->second->transcript->jumpToSourceMessage(jumpRequest.message);
                sourceJumpRevision = jumpRequest.revision;
            }
    }
    media->update(width, height, scale, window.makePreviewContextCurrent);
    for (const auto &[id, view] : views)
        if (!view->visible() || !view->composer->visible())
            view->pane.focusComposer = false;
    if (reactionTarget) {
        const auto source = views.find(workspace.focused);
        if (source == views.end() || source->second->pane.buffer != reactionTarget->buffer ||
            !model.buffers.contains(reactionTarget->buffer)) {
            model.status = "The selected conversation is no longer available";
            finishPicker();
        }
    }
    validateTextInsertion();
    if (paletteOpen || jumpOpen || pickerOpen() || dialogs->active())
        for (auto &[id, pane] : workspace.panes)
            pane.focusComposer = false;
    editors.sync();
    if (uploadMenuAnchor && (uploadMenuDismissed || !uploadMenuCurrent()))
        closeUploadMenu();
    restoreJumpFocus(false);
    syncUploadPanel();
    modeLine->sync(scale, navigationMode, chord, statusControlsAvailable());
    modeLine->setContentBottomInset(footerGap + footerRuleHeight);
    place(*modeLine, outer, footerTop + footerRuleHeight, std::max(0.f, width - 2 * outer),
          footerHeight - footerRuleHeight);
    if (windowActive)
        repairFocus();
    if (paletteOpen && paletteTracksBuffers) {
        bool changed = paletteSources.size() != model.buffers.size();
        auto source = paletteSources.begin();
        for (auto buffer = model.buffers.begin(); !changed && buffer != model.buffers.end();
             ++buffer, ++source)
            changed = source->id != buffer->first || source->target != buffer->second.target ||
                      source->title != buffer->second.title || source->kind != buffer->second.kind ||
                      source->archived != buffer->second.archived ||
                      source->caption != serverDisplayName(model, buffer->second.server);
        if (changed) {
            rebuildMatches(true);
        }
    }
    place(*palette, 0, 0, width, height);
    place(*jump, 0, 0, width, height);
    const float paletteWidth = std::min(620 * scale, width - 20 * scale),
                paletteHeight = std::min(480 * scale, height - 30 * scale);
    place(*palettePanel, (width - paletteWidth) / 2, (height - paletteHeight) / 2, paletteWidth,
          paletteHeight);
    for (const auto &content : palettePanel->children())
        place(*content, 0, 0, paletteWidth, paletteHeight);
    if (paletteOpen) {
        const auto paletteFill = themeForegroundColor("surface_container_high");
        palettePanel->setFill(paletteFill);
        paletteTitle->setColor(
            themePairedForeground(paletteFill, themeForegroundColor("on_surface")));
        paletteHelp->setColor(
            themePairedForeground(paletteFill, themeForegroundColor("on_surface_variant")));
    }
    palettePanel->setRadius(themeCornerRadius());
    paletteQuery->setFrameRadius(themeCornerRadius());
    if (paletteScale != scale || paletteFont != themeUiFont().family ||
        paletteFeatures != themeUiFont().features || paletteWeight != themeUiFont().weight) {
        paletteScale = scale;
        paletteFont = themeUiFont().family;
        paletteFeatures = themeUiFont().features;
        paletteWeight = themeUiFont().weight;
        paletteQuery->setFontSize(16 * scale);
        paletteQuery->setFontFamily(paletteFont);
        paletteQuery->setFontFeatures(paletteFeatures);
        paletteQuery->setFontWeight(paletteWeight);
        paletteTitle->setFontSize(18 * scale);
        paletteHelp->setFontSize(12 * scale);
        paletteTitle->setFontFamily(paletteFont);
        paletteHelp->setFontFamily(paletteFont);
        paletteTitle->setFontWeight(paletteWeight);
        paletteHelp->setFontWeight(paletteWeight);
        for (const auto &node : palettePanel->children())
            if (auto *column = dynamic_cast<Flex *>(node.get())) {
                column->setGap(10 * scale);
                column->setPadding(16 * scale);
            }
        paletteList->setContentScale(scale);
        for (auto *row : paletteRows) {
            row->setFontSize(14 * scale);
            if (row->label()) {
                row->label()->setFontFamily(paletteFont);
                row->label()->setFontWeight(paletteWeight);
            }
            row->setRadius(themeCornerRadius());
        }
    }
    const float edge = 5 * scale;
    const std::array<WorkspaceRect, 8> edgeRects = {{{0, 0, edge, edge},
                                                     {edge, 0, width - 2 * edge, edge},
                                                     {width - edge, 0, edge, edge},
                                                     {width - edge, edge, edge, height - 2 * edge},
                                                     {width - edge, height - edge, edge, edge},
                                                     {edge, height - edge, width - 2 * edge, edge},
                                                     {0, height - edge, edge, edge},
                                                     {0, edge, edge, height - 2 * edge}}};
    for (std::size_t i = 0; i < resizeEdges.size(); ++i) {
        place(*resizeEdges[i], edgeRects[i]);
        resizeEdges[i]->setVisible(!(window.maximized && window.maximized()));
    }
    workspace.persist();
    persistShell();
    publishedActive = model.activeBuffer;
}
bool Ui::Impl::repairFocus() {
    auto *area = dispatcher ? dispatcher->focusedArea() : nullptr;
    if (!area || visibleWithinNode(area, scene.get()))
        return false;
    // A retained control can become hidden or detached after a filter or buffer change.
    Node *target = scene.get();
    if (jumpOpen)
        target = jump;
    else if (paletteOpen)
        target = palette;
    else if (pickerOpen() && !dialogs->active())
        target = picker;
    else if (dialogs->active())
        target = dialogs;
    else if (topicSource)
        target = topicPopover;
    else if (uploadPanel->visible() && withinNode(area, uploadPanel))
        target = uploadText->visible() ? static_cast<Node *>(uploadText) : uploadButtons[3];
    else if (const auto view = views.find(workspace.focused);
             view != views.end() && view->second->visible()) {
        if (view->second->composer->visible())
            target = view->second->composer;
        else if (view->second->welcomeScroll->visible())
            target = view->second->welcomeScroll;
        else
            target = view->second->titleLine;
    } else
        target = sidebar;
    dispatcher->setFocus(dispatcher->firstTabFocusUnder(target));
    return true;
}
bool Ui::Impl::key(const InputArea::KeyData &event, std::uint32_t physicalKey, bool repeat) {
    const bool physical = physicalKey > 0 && physicalKey < consumedPhysical.size();
    const auto keyId = physical ? physicalKey | 0x80000000u : xkb_keysym_to_lower(event.sym);
    const auto isConsumed = [&] {
        return physical ? consumedPhysical[physicalKey] : consumed.contains(keyId);
    };
    const auto consume = [&] {
        if (physical)
            consumedPhysical.set(physicalKey);
        else
            consumed.insert(keyId);
        return true;
    };
    if (const auto *pane = activePaneView(); pane && dispatcher && windowActive) {
        auto *area = dispatcher->focusedArea();
        bool handled = false;
        pane->withRide([&](auto &ride) {
            if (ride.visible() && withinNode(area, &ride) && statusControlsAvailable())
                handled = ride.handleKey(area, event, event.pressed && (repeat || isConsumed()));
        });
        if (handled && event.pressed)
            return consume();
    }
    auto *game = activeFurnace();
    if (game && game->actionGame() && event.pressed) {
        auto *area = dispatcher ? dispatcher->focusedArea() : nullptr;
        if (!event.preedit && dispatcher && KeySymbol::isTab(event.sym)) {
            dispatcher->cycleTabFocusInSubtree(game->controls(),
                                               event.sym == XKB_KEY_ISO_Left_Tab ||
                                                   (event.modifiers & KeyMod::Shift));
        } else if (!event.preedit && !event.modifiers && KeySymbol::isEnterOrSpace(event.sym) &&
                   withinNode(area, game->controls())) {
            return false;
        } else if (!isConsumed()) {
            game->handleKey(event);
        }
        return consume();
    }
    if (game && game->playing() && (!event.pressed || !isConsumed()) && game->handleKey(event) &&
        event.pressed)
        return consume();
    if (!event.pressed) {
        const bool mediaHandled = media->handleKey(event);
        if (jumpActivationKey == keyId)
            jumpActivationKey = 0;
        if (pickerActivationKey == keyId)
            pickerActivationKey = 0;
        repeatCommands.erase(keyId);
        const bool handled = isConsumed();
        if (physical)
            consumedPhysical.reset(physicalKey);
        else
            consumed.erase(keyId);
        return handled || mediaHandled;
    }
    if (!event.preedit && event.sym == XKB_KEY_Escape) {
        bool stopped = false;
        for (const auto &[id, view] : views)
            stopped |= view->transcript->cancelAutoscroll();
        if (stopped)
            return consume();
    }
    if (!event.preedit && event.sym == XKB_KEY_g && event.modifiers == KeyMod::Ctrl)
        model.status.clear();
    const auto keyStroke = bindingStroke(event);
    const bool nativeLineEnd = !event.preedit && chord.empty() && keyStroke == "c-e" &&
                               nativeInputFor(dispatcher ? dispatcher->focusedArea() : nullptr);
    if (!nativeLineEnd && media->handleKey(event))
        return consume();
    const bool modifierOnly = KeySymbol::isModifier(event.sym);
    if (!modifierOnly) {
        if (!synchronizeKeyInput(event.sym))
            throw std::logic_error("Keyboard input cannot be dispatched during native layout");
        // Resolve prior native-control actions and explicit composer focus before this key.
        if (!pending.empty())
            refresh();
        else if (!paletteOpen && !jumpOpen && !pickerOpen() && !dialogs->active()) {
            const auto pane = workspace.panes.find(workspace.focused);
            if (pane != workspace.panes.end() && pane->second.focusComposer)
                editors.sync();
        }
        if (!synchronizeKeyInput(event.sym))
            throw std::logic_error("Keyboard input cannot be dispatched during native layout");
        if (repairFocus())
            return consume();
    }
    auto *focusedInput = nativeInputFor(dispatcher ? dispatcher->focusedArea() : nullptr);
    const auto &bindings = keyBindings();
    if (!event.preedit && chord.empty() && keyStroke == "c-e" && focusedInput &&
        !focusedInput->composing() && !editors.composing()) {
        const bool customBinding =
            std::any_of(bindings.begin(), bindings.end(), [](const auto &entry) {
                return entry.first != "message-react" &&
                       (entry.second == "c-e" || entry.second.starts_with("c-e "));
            });
        if (!customBinding) {
            if (isConsumed())
                return true;
            if (dispatcher && editors.ownsFocus(dispatcher->focusedArea())) {
                if (auto pane = workspace.panes.find(workspace.focused);
                    pane != workspace.panes.end())
                    editors.execute("end-of-line", pane->second);
            } else {
                // Native non-composer Inputs still need hard-line rather than visual-row end.
                auto state = focusedInput->editingState();
                const auto end = focusedInput->value().find('\n', focusedInput->cursorPosition());
                state.current.cursorPos = state.current.selectionAnchor =
                    end == std::string::npos ? focusedInput->value().size() : end;
                focusedInput->restoreEditingState(state, Input::RestoreMode::Command);
            }
            return consume();
        }
    }
    if (nativeLineEnd && media->handleKey(event))
        return consume();
    if (topicSource) {
        if (keyStroke == "c-g") {
            dismissTopic();
            return consume();
        }
        if (topicPopover->handleKey(event))
            return consume();
        return false; // Native topic selection/copy/navigation, never global chat commands.
    }
    const int listStep = event.preedit ? 0 : emacsListStep(event.sym, event.modifiers);
    const bool listUp = event.sym == XKB_KEY_Up || listStep < 0;
    const bool listDown = event.sym == XKB_KEY_Down || listStep > 0;
    if (jumpOpen) {
        if (jumpActivationKey == keyId && isConsumed())
            return true;
        const bool up = listUp || event.sym == XKB_KEY_KP_Up;
        const bool down = listDown || event.sym == XKB_KEY_KP_Down;
        const bool scrolling =
            up || down || KeySymbol::isPageUp(event.sym) || KeySymbol::isPageDown(event.sym);
        bool cancel = event.sym == XKB_KEY_Escape || keyStroke == "c-g" || event.preedit;
        if (!cancel && isConsumed() && event.sym != XKB_KEY_BackSpace && !scrolling)
            return true;
        bool cancelPrefix = false;
        if (!cancel && !isConsumed() && !KeySymbol::isModifier(event.sym) && !keyStroke.empty() &&
            !jumpCancelBinding.empty()) {
            const auto full =
                jumpCancelChord.empty() ? keyStroke : jumpCancelChord + " " + keyStroke;
            if (full == jumpCancelBinding)
                cancel = true;
            else if (jumpCancelBinding.starts_with(full + " ")) {
                jumpCancelChord = full;
                cancelPrefix = true;
            } else if (!jumpCancelChord.empty())
                cancel = true;
        }
        if (cancel)
            finishJump(false);
        else if (!cancelPrefix) {
            if (event.sym == XKB_KEY_BackSpace) {
                if (!jumpPrefix.empty()) {
                    jumpPrefix.pop_back();
                    updateJumpCandidates();
                }
            } else if (scrolling) {
                const bool previous = up || KeySymbol::isPageUp(event.sym);
                const float step =
                    up || down ? 52 * scale : std::max(52 * scale, conversationRect.height * .8f);
                sidebar->scrollHintCandidates(previous ? -step : step);
                jump->markLayoutDirty();
            } else if (!KeySymbol::isModifier(event.sym)) {
                const char letter = ui_logic::jumpHintKey(event.utf32 ? event.utf32 : event.sym);
                if (!(event.modifiers & (KeyMod::Ctrl | KeyMod::Alt | KeyMod::Super)) && letter) {
                    jumpPrefix.push_back(letter);
                    const auto hints = jump->hints();
                    const auto exact =
                        std::find_if(hints.begin(), hints.end(),
                                     [&](const auto &hint) { return hint.keys == jumpPrefix; });
                    if (exact != hints.end())
                        finishJump(true, exact->buffer);
                    else
                        updateJumpCandidates();
                } else
                    finishJump(false);
            }
        }
        refresh();
        return consume();
    }
    if (pickerOpen() && !paletteOpen && !dialogs->active()) {
        const bool imeText = event.preedit || event.utf32 >= 0x80;
        const bool cancel = event.sym == XKB_KEY_Escape || keyStroke == "c-g";
        if (!imeText && isConsumed() && (pickerActivationKey == keyId || cancel))
            return true;
        if (picker->handleKey(event)) {
            if (cancel && pickerOpen())
                pickerActivationKey = keyId;
            return consume();
        }
        return false;
    }
    if (!paletteOpen && !dialogs->active() && uploadStage == UploadStage::Review &&
        !event.preedit && !event.modifiers && KeySymbol::isEnter(event.sym)) {
        if (isConsumed())
            return true;
        auto *area = dispatcher ? dispatcher->focusedArea() : nullptr;
        if (withinNode(area, uploadPanel) && nativeInputFor(area))
            return false;
        const auto focused = std::ranges::find_if(
            uploadButtons, [area](const auto *button) { return button->inputArea() == area; });
        auto *button = focused != uploadButtons.end()          ? *focused
                       : privateUpload.requiresOriginalConsent ? nullptr
                                                               : uploadButtons[0];
        if (button && button->enabled() && visibleWithinNode(button, uploadPanel))
            button->inputArea()->dispatchKey(event.sym, event.utf32, event.modifiers, true);
        return consume();
    }
    if (!paletteOpen && !dialogs->active() &&
        editors.handleCompositionKey(event.sym, event.utf32, event.modifiers, event.preedit,
                                     isConsumed(), bindings))
        return consume();
    if (event.preedit)
        return false;
    if (keyStroke.empty())
        return false;
    // Completion consumes only its focused, non-composing Input's active popup.
    if (chord.empty() && !paletteOpen && !dialogs->active() &&
        editors.handleCompletionKey(event.sym, event.modifiers))
        return consume();
    auto *area = dispatcher ? dispatcher->focusedArea() : nullptr;
    auto *nativeInput = area ? dynamic_cast<Input *>(area->textInputClient()) : nullptr;
    if (isConsumed() && !(paletteOpen && (listUp || listDown))) {
        if (dialogs->settingsOpen() && (listUp || listDown) && area && !area->capturesAllKeys() &&
            (!nativeInput || !nativeInput->composing()) && dialogs->handleKey(event))
            return true;
        if (const auto repeat = repeatCommands.find(keyId);
            repeat != repeatCommands.end() && !paletteOpen && !dialogs->active()) {
            if (repeat->second == "scroll-up" || repeat->second == "scroll-down" ||
                repeat->second == "beginning-of-buffer" || repeat->second == "end-of-buffer") {
                auto *focused = dispatcher ? dispatcher->focusedArea() : nullptr;
                auto *input = focused ? dynamic_cast<Input *>(focused->textInputClient()) : nullptr;
                if ((!editors.ownsFocus(focused) && !transcriptOwnsFocus()) ||
                    editors.composing() || (input && input->composing()))
                    return true;
            }
            if (repeat->second == "message-prev" || repeat->second == "message-next" ||
                repeat->second == "scroll-up" || repeat->second == "scroll-down" ||
                repeat->second == "beginning-of-buffer" || repeat->second == "end-of-buffer") {
                run(repeat->second);
                refresh();
                return true;
            }
            if (repeat->second.starts_with("@selection:")) {
                if (transcriptOwnsFocus())
                    if (const auto view = views.find(workspace.focused); view != views.end())
                        view->second->transcript->textSelectionCommand(
                            std::string_view(repeat->second).substr(11));
                refresh();
                return true;
            }
            if (repeat->second == "@transcript") {
                if (const auto view = views.find(workspace.focused); view != views.end())
                    view->second->transcript->handleKey(event);
            } else if (!dispatcher || editors.ownsFocus(dispatcher->focusedArea())) {
                if (auto pane = workspace.panes.find(workspace.focused);
                    pane != workspace.panes.end())
                    editors.execute(repeat->second, pane->second);
            }
            editors.sync();
        }
        return true;
    }
    if ((nativeInput && nativeInput->composing()) || editors.composing()) {
        if (keyStroke == "c-g" || event.sym == XKB_KEY_Escape) {
            if (editors.ownsFocus(area)) {
                if (auto p = workspace.panes.find(workspace.focused); p != workspace.panes.end())
                    editors.execute("cancel", p->second);
            } else if (nativeInput)
                nativeInput->textInputResetPreedit();
            chord.clear();
            return consume();
        }
        return false;
    }
    if (dialogs->active() && !paletteOpen) {
        if (dialogs->handleKey(event))
            return consume();
        if (!dialogs->settingsOpen())
            return false;
    }
    if (listStep && chord.empty() && !paletteOpen && area &&
        area->tabFocusKey() == "people-members") {
        area->dispatchKey(event.sym, event.utf32, event.modifiers, event.pressed, event.preedit);
        return true;
    }
    if (paletteOpen) {
        if (event.sym == XKB_KEY_Escape || keyStroke == "c-g") {
            dismissPalette();
            return consume();
        }
        const bool resultFocused = withinNode(area, paletteList->content());
        if (listUp || listDown) {
            if (!matches.empty()) {
                if (resultFocused) {
                    const auto row = std::ranges::find(paletteRows, area, &Button::inputArea);
                    if (row != paletteRows.end())
                        selected = paletteStart + std::size_t(row - paletteRows.begin());
                }
                if (listUp)
                    selected = selected ? selected - 1 : matches.size() - 1;
                else
                    selected = (selected + 1) % matches.size();
                if (selected < paletteStart || selected >= paletteStart + paletteRows.size())
                    rebuildPaletteRows();
                for (std::size_t i = 0; i < paletteRows.size(); ++i)
                    paletteRows[i]->setSelected(paletteStart + i == selected);
                if (selected >= paletteStart && selected - paletteStart < paletteRows.size()) {
                    auto *row = paletteRows[selected - paletteStart];
                    if (resultFocused)
                        dispatcher->setFocus(row->inputArea());
                    paletteList->requestScrollIntoView(row);
                }
            }
            return consume();
        }
        if (event.sym == XKB_KEY_Return || event.sym == XKB_KEY_KP_Enter) {
            if (resultFocused)
                area->dispatchKey(event.sym, event.utf32, event.modifiers, event.pressed,
                                  event.preedit);
            else
                choose();
            if (jumpOpen)
                jumpActivationKey = keyId;
            if (pickerOpen())
                pickerActivationKey = keyId;
            return consume();
        }
        if (KeySymbol::isTab(event.sym)) {
            if (dispatcher)
                dispatcher->cycleTabFocusInSubtree(palette, event.sym == XKB_KEY_ISO_Left_Tab ||
                                                                (event.modifiers & KeyMod::Shift));
            return consume();
        }
        return false;
    }
    if (area && statusControlsAvailable() && !event.preedit && !event.modifiers &&
        KeySymbol::isEnterOrSpace(event.sym) && withinNode(area, modeLine)) {
        area->dispatchKey(event.sym, event.utf32, event.modifiers, event.pressed, event.preedit);
        return consume();
    }
    if (!dialogs->active())
        if (const auto view = views.find(workspace.focused);
            view != views.end() && view->second->transcript->handleTypingKey(event)) {
            repeatCommands[keyId] = "@transcript";
            return consume();
        }
    bool composer = !dispatcher || editors.ownsFocus(dispatcher->focusedArea());
    const std::string full = chord.empty() ? keyStroke : chord + " " + keyStroke;
    auto view = views.find(workspace.focused);
    auto *transcript = !dialogs->active() && transcriptOwnsFocus() && view != views.end()
                           ? view->second->transcript
                           : nullptr;
    const auto movement = [](std::string_view command) {
        return command == "backward-char" || command == "forward-char" ||
               command == "beginning-of-line" || command == "end-of-line";
    };
    const bool selecting = transcript && transcript->keyboardTextSelection();
    const bool stockLineEnd =
        selecting && full == "c-e" &&
        (!model.settings.bindings.contains("end-of-line") ||
         model.settings.bindings.at("end-of-line").empty()) &&
        std::none_of(bindings.begin(), bindings.end(), [](const auto &entry) {
            return entry.first != "message-react" &&
                   (entry.second == "c-e" || entry.second.starts_with("c-e "));
        });
    const auto extends = [&](std::string_view candidate) {
        return candidate.size() > full.size() && candidate.starts_with(full) &&
               candidate[full.size()] == ' ';
    };
    const bool selectionBinding =
        selecting &&
        (stockLineEnd || std::any_of(bindings.begin(), bindings.end(), [&](const auto &entry) {
             return movement(entry.first) && (entry.second == full || extends(entry.second));
         }));
    bool prefix = false;
    const std::string *matched = nullptr;
    bool scrollCommand = false;
    if (stockLineEnd) {
        static const std::string lineEnd = "end-of-line";
        matched = &lineEnd;
    }
    for (const auto &[command, candidate] : bindings) {
        const bool scrolling = command == "scroll-up" || command == "scroll-down" ||
                               command == "beginning-of-buffer" || command == "end-of-buffer";
        if (!candidate.starts_with(full) ||
            (!workspaceCommand(command) && !composer &&
             !((command == "copy-region" || scrolling || command == "set-mark" ||
                (movement(command) && transcript && transcript->keyboardTextSelection())) &&
               transcript)) ||
            (command == "message-react" && (!transcriptOwnsFocus() || selectionBinding)) ||
            (scrolling && dialogs->active()) ||
            (dialogs->active() &&
             (command.starts_with('/') || command == "message-prev" || command == "message-next" ||
              command == "message-reply" || command == "message-react" || command == "insert-text" ||
              command == "conversation-back" || command == "conversation-forward" ||
              command == "next-activity")))
            continue;
        if (candidate == full) {
            matched = &command;
            scrollCommand = scrolling;
            break;
        }
        prefix |= extends(candidate);
    }
    if (matched) {
        const auto &command = *matched;
        if (!synchronizeInput())
            throw std::logic_error("Commands cannot be dispatched during native layout");
        chord.clear();
        if (transcript && (command == "set-mark" || (movement(command) && selecting))) {
            transcript->textSelectionCommand(command);
            if (movement(command))
                repeatCommands[keyId] = "@selection:" + command;
            refresh();
            return consume();
        }
        if (command.starts_with("backward-") || command.starts_with("forward-") ||
            command == "previous-line" || command == "next-line" || command == "delete-char" ||
            command == "kill-word" || command == "history-previous" || command == "history-next" ||
            command == "message-prev" || command == "message-next" || scrollCommand)
            repeatCommands[keyId] = command;
        if (composer && !workspaceCommand(command) && command != "copy-region" &&
            command != "cycle-spelling" && !scrollCommand)
            composerEdited(workspace.focused);
        run(command);
        if (command == "jump-channel" && jumpOpen)
            jumpActivationKey = keyId;
        if ((command == "message-react" || command == "insert-text") && pickerOpen())
            pickerActivationKey = keyId;
        refresh();
        return consume();
    }
    if (prefix) {
        chord = full;
        return consume();
    }
    if (!chord.empty()) {
        model.status = "Unbound chord: " + full;
        chord.clear();
        return consume();
    }
    if (transcript && transcript->keyboardTextSelection() && chord.empty() && !event.modifiers &&
        (event.sym == XKB_KEY_Left || event.sym == XKB_KEY_Right)) {
        const std::string command = event.sym == XKB_KEY_Left ? "backward-char" : "forward-char";
        transcript->textSelectionCommand(command);
        repeatCommands[keyId] = "@selection:" + command;
        refresh();
        return consume();
    }
    if (!dialogs->active() && keyStroke == "c-c" &&
        (transcriptOwnsFocus() || (dispatcher && editors.ownsFocus(dispatcher->focusedArea()))))
        if (const auto view = views.find(workspace.focused);
            view != views.end() && view->second->transcript->copySelection())
            return consume();
    if (event.sym == XKB_KEY_Escape) {
        run("cancel");
        refresh();
        return consume();
    }
    if (const auto view = views.find(workspace.focused);
        view != views.end() && view->second->transcript->handleKey(event)) {
        repeatCommands[keyId] = "@transcript";
        return consume();
    }
    if (KeySymbol::isTab(event.sym) && (event.modifiers == 0 || event.modifiers == KeyMod::Shift) &&
        editors.focusControls(event.modifiers == KeyMod::Shift))
        return consume();
    if (!composer && dispatcher && !dialogs->active() && !media->modalActive() &&
        uploadStage == UploadStage::Closed &&
        (!area || (!area->textInputClient() && !area->capturesAllKeys())) &&
        isPlainPrintableKey(event.utf32, event.modifiers, event.preedit) &&
        // Space still activates a focused native control rather than becoming draft text.
        (!area || event.utf32 != ' ')) {
        if (const auto view = views.find(workspace.focused);
            view != views.end() && view->second->visible() && view->second->composer->visible()) {
            const auto focusKey = "composer:" + std::to_string(workspace.focused) + ":input";
            dispatcher->restoreTabFocus(
                {.index = std::nullopt, .key = focusKey, .fallbackKey = std::nullopt});
            area = dispatcher->focusedArea();
            composer = area && area->tabFocusKey() == focusKey && editors.ownsFocus(area);
        }
    }
    // Leave the original event unhandled: native Input inserts it exactly once after focus.
    if (composer && ((event.utf32 >= 0x20 &&
                      !(event.modifiers & (KeyMod::Ctrl | KeyMod::Alt | KeyMod::Super))) ||
                     KeySymbol::isLeft(event.sym) || KeySymbol::isRight(event.sym) ||
                     KeySymbol::isUp(event.sym) || KeySymbol::isDown(event.sym) ||
                     KeySymbol::isHome(event.sym) || KeySymbol::isEnd(event.sym) ||
                     KeySymbol::isPageUp(event.sym) || KeySymbol::isPageDown(event.sym) ||
                     KeySymbol::isBackspaceOrDelete(event.sym) || KeySymbol::isEnter(event.sym) ||
                     keyStroke == "c-v" || keyStroke == "c-x" || keyStroke == "c-z" ||
                     keyStroke == "s-insert" || keyStroke == "s-delete"))
        composerEdited(workspace.focused);
    return false;
}

Ui::Ui(Model &model, TextClipboard &clipboard) : impl_(std::make_unique<Impl>(model, clipboard)) {}
Ui::~Ui() = default;
Node &Ui::root() { return *impl_->scene; }
void Ui::setInputDispatcher(InputDispatcher &dispatcher) {
    impl_->dispatcher = &dispatcher;
    impl_->editors.setInputDispatcher(dispatcher);
    impl_->media->setInputDispatcher(dispatcher);
    if (impl_->picker)
        impl_->picker->setInputDispatcher(dispatcher);
    if (impl_->topicPopover)
        impl_->topicPopover->setInputDispatcher(dispatcher);
    for (const auto &[id, view] : impl_->views) {
        view->titleLine->setInputDispatcher(dispatcher);
        view->transcript->setInputDispatcher(dispatcher);
    }
    dispatcher.setFocusChangeCallback([this](InputArea *previous, InputArea *area) {
        if (auto *input = nativeInputFor(previous))
            input->setWindowActive(true);
        if (auto *input = nativeInputFor(area))
            input->setWindowActive(impl_->windowActive);
        if (impl_->jumpRestorePending && !impl_->restoringJumpFocus && area != impl_->jump)
            impl_->completeJumpRestore();
        if (!area)
            return;
        if (const auto *pane = impl_->activePaneView())
            pane->withRide([&](auto &ride) {
                if (!withinNode(area, &ride))
                    ride.pause();
            });
        if (auto *game = impl_->activeFurnace(); game && game->playing()) {
            if (game->owns(area)) {
                impl_->conversationFocus = 0;
                return;
            }
            if (game->actionGame())
                return;
            game->pause();
        }
        impl_->conversationFocus = 0;
        bool sidebarFocus = false, transcriptFocus = false;
        for (Node *node = area; node; node = node->parent()) {
            if (node == impl_->sidebar) {
                sidebarFocus = true;
                break;
            }
            if (dynamic_cast<TranscriptView *>(node)) {
                transcriptFocus = true;
                break;
            }
        }
        const bool restoringSidebar = impl_->restoringJumpFocus && sidebarFocus;
        const std::string_view focusKey = area->tabFocusKey();
        const bool canvasKeyboard =
            focusKey.starts_with("transcript:") && focusKey.ends_with(":keyboard");
        const bool suppressPointerReveal = impl_->pointerOwnsTranscriptViewport && transcriptFocus;
        if (sidebarFocus && !restoringSidebar)
            impl_->sidebar->cancelHintScrollRestore();
        bool queuedReveal = false;
        for (Node *node = area; node; node = node->parent()) {
            // The keyboard target covers the canvas, not a particular history row.
            if (!restoringSidebar && !canvasKeyboard && !suppressPointerReveal)
                if (auto *scroll = dynamic_cast<ScrollView *>(node)) {
                    scroll->requestScrollIntoView(area);
                    queuedReveal = true;
                    if (impl_->restoringJumpFocus)
                        impl_->jumpRevealQueued = true;
                }
            for (const auto &[id, view] : impl_->views) {
                if (node == view->transcript && queuedReveal)
                    view->transcript->noteFocusReveal(!impl_->restoringJumpFocus &&
                                                      !impl_->inputSynchronizing);
                if (node == view) {
                    impl_->conversationFocus = id;
                    return;
                }
            }
        }
    });
    if (auto *input = nativeInputFor(dispatcher.focusedArea()))
        input->setWindowActive(impl_->windowActive);
    impl_->dialogs->setInputDispatcher(dispatcher);
}
void Ui::setWindowActive(bool active) {
    if (const auto *pane = impl_->activePaneView(); pane && !active)
        pane->withRide([](auto &ride) { ride.pause(); });
    if (auto *game = impl_->activeFurnace(); game && game->actionGame())
        game->setSuspended(!active);
    else if (!active && impl_->windowActive)
        impl_->pauseFurnace();
    if (!active && impl_->windowActive) {
        impl_->chord.clear();
        impl_->consumed.clear();
        impl_->consumedPhysical.reset();
        impl_->repeatCommands.clear();
    }
    impl_->windowActive = active;
    impl_->media->setWindowActive(active);
    if (impl_->dispatcher)
        if (auto *input = nativeInputFor(impl_->dispatcher->focusedArea()))
            input->setWindowActive(active);
    for (const auto &[id, view] : impl_->views) {
        view->transcript->setWindowActive(active);
        if (!active)
            view->transcript->setReadEligible(false);
    }
}
bool Ui::chatSummaryRunning() const {
    return impl_->chatSummary && !impl_->chatSummary->cancelled;
}
void Ui::update(float width, float height, float nativeRenderScale) {
    width = std::max(1.f, width);
    height = std::max(1.f, height);
    const bool viewportResized = impl_->width != width || impl_->height != height;
    if (viewportResized) {
        if (impl_->widthDrag)
            impl_->retirePointerCapture();
        impl_->inputGeometryPending = true;
    }
    impl_->width = width;
    impl_->height = height;
    (void)nativeRenderScale; // Output density is exclusively renderer-owned.
    impl_->observeLocalResets();
    impl_->pollUpload();
    impl_->pollChatSummary();
    impl_->refresh(viewportResized ? Impl::ShellResize::Viewport : Impl::ShellResize::None);
}
void Ui::applyPendingResize() {
    if (impl_->widthDragSceneX)
        impl_->applyWidthDrag(*impl_->widthDragSceneX);
}
void Ui::invalidateInputGeometry() {
    if (impl_->widthDrag)
        impl_->retirePointerCapture();
    impl_->inputGeometryPending = true;
}
bool Ui::synchronizeInput(std::uint32_t keySym) { return impl_->synchronizeKeyInput(keySym); }
bool Ui::handleKey(const InputArea::KeyData &key, std::uint32_t physicalKey, bool repeat) {
    return impl_->key(key, physicalKey, repeat);
}
void Ui::prepareMousePress() {
    if (impl_->touchPanel == Impl::TouchPanel::None)
        return;
    if (impl_->touchPanel == Impl::TouchPanel::Captured) {
        if (impl_->pressedPointer[1].test(BTN_LEFT))
            impl_->suppressedPointer[1].set(BTN_LEFT);
        impl_->touchPanel = Impl::TouchPanel::None;
    } else
        impl_->cancelPointerCapture();
}
bool Ui::prepareTouchPress() {
    impl_->retireHiddenPointerCapture();
    const bool captured = impl_->dispatcher && impl_->dispatcher->pointerCaptured();
    impl_->touchPanel = captured ? Impl::TouchPanel::Captured : Impl::TouchPanel::None;
    impl_->jumpTouchActive = impl_->jumpTouchDragged = false;
    impl_->pressedPointer[1].reset();
    impl_->suppressedPointer[1].reset();
    if (captured) {
        impl_->pressedPointer[1].set(BTN_LEFT);
        impl_->suppressedPointer[1].set(BTN_LEFT);
    }
    return captured;
}
bool Ui::retiredTouch() const { return impl_->suppressedPointer[1].test(BTN_LEFT); }
bool Ui::consumeTouchLeave() {
    // A pre-frame cancellation may emit Leave without ever delivering Enter/Down.
    const bool retired =
        retiredTouch() || (impl_->touchPanel == Impl::TouchPanel::None && impl_->dispatcher &&
                           impl_->dispatcher->pointerCaptured());
    impl_->suppressedPointer[1].reset();
    discardPointerRelease(BTN_LEFT, true);
    return retired;
}
void Ui::discardPointerRelease(std::uint32_t button, bool touch) {
    const std::size_t source = touch ? 1 : 0;
    if (touch) {
        impl_->touchPanel = Impl::TouchPanel::None;
        impl_->jumpTouchActive = impl_->jumpTouchDragged = false;
        impl_->pressedPointer[source].reset();
        // Native touch-up is followed by Leave; keep its retired-stream marker until then.
    } else if (button < impl_->pressedPointer[source].size()) {
        impl_->pressedPointer[source].reset(button);
        impl_->suppressedPointer[source].reset(button);
    }
}
bool Ui::handlePointerButton(std::uint32_t button, bool pressed, float x, float y, bool touch) {
    bool stoppedAutoscroll = false;
    if (pressed)
        for (const auto &[id, view] : impl_->views)
            stoppedAutoscroll |= view->transcript->cancelAutoscroll();
    if (pressed && !touch)
        prepareMousePress();
    const std::size_t source = touch ? 1 : 0;
    if (!pressed &&
        (button >= impl_->suppressedPointer[source].size() ||
         !impl_->suppressedPointer[source][button]) &&
        !impl_->synchronizePointerInput(x, y, false, button == BTN_LEFT))
        throw std::logic_error("Pointer release cannot be dispatched during native layout");
    if (touch && button == BTN_LEFT) {
        if (!pressed)
            impl_->touchPanel = Impl::TouchPanel::None;
        else {
            if (prepareTouchPress())
                return true;
            auto *origin = impl_->dispatcher ? impl_->dispatcher->inputAreaAt(x, y) : nullptr;
            impl_->touchPanel = withinNode(origin, impl_->sidebar)  ? Impl::TouchPanel::Navigation
                                : withinNode(origin, impl_->people) ? Impl::TouchPanel::People
                                                                    : Impl::TouchPanel::Other;
        }
    }
    if (button < impl_->pressedPointer[source].size()) {
        if (pressed) {
            impl_->suppressedPointer[source].reset(button);
            impl_->pressedPointer[source].set(button);
        } else {
            impl_->pressedPointer[source].reset(button);
            if (impl_->suppressedPointer[source][button]) {
                if (!touch)
                    impl_->suppressedPointer[source].reset(button);
                return true;
            }
        }
    }
    if (pressed && stoppedAutoscroll) {
        if (button < impl_->suppressedPointer[source].size())
            impl_->suppressedPointer[source].set(button);
        return true;
    }
    if (pressed && impl_->dispatcher)
        if (const auto *pane = impl_->activePaneView())
            pane->withRide([&](auto &ride) {
                if (ride.visible() && !withinNode(impl_->dispatcher->inputAreaAt(x, y), &ride))
                    ride.pause();
            });
    bool leavingGame = false;
    if (pressed && impl_->dispatcher)
        if (auto *game = impl_->activeFurnace(); game && game->playing()) {
            auto *hit = impl_->dispatcher->inputAreaAt(x, y);
            if (game->owns(hit))
                return false;
            if (game->actionGame()) {
                const bool windowControl =
                    hit == impl_->titleMove || withinNode(hit, impl_->windowButtons.back()) ||
                    std::ranges::find(impl_->resizeEdges, hit) != impl_->resizeEdges.end();
                const bool navigating =
                    withinNode(hit, impl_->sidebar) || withinNode(hit, impl_->rail);
                if (windowControl || navigating)
                    return false;
                if (button < impl_->suppressedPointer[source].size())
                    impl_->suppressedPointer[source].set(button);
                return true;
            }
            game->pause();
            leavingGame = true;
        }
    if (pressed && !touch && button == BTN_MIDDLE && impl_->dispatcher && !impl_->jumpOpen &&
        !impl_->paletteOpen && !impl_->pickerOpen() && !impl_->topicSource &&
        impl_->uploadStage == Impl::UploadStage::Closed && !impl_->dialogs->active()) {
        auto *hit = impl_->dispatcher->inputAreaAt(x, y);
        for (const auto &[id, view] : impl_->views)
            if (withinNode(hit, view->transcript) && view->transcript->beginAutoscroll(x, y)) {
                impl_->suppressedPointer[source].set(button);
                return true;
            }
    }
    if (pressed && !leavingGame && impl_->dispatcher && !impl_->jumpOpen && !impl_->paletteOpen &&
        !impl_->pickerOpen() && !impl_->dialogs->active()) {
        const auto view = impl_->views.find(impl_->workspace.focused);
        auto *hit = impl_->dispatcher->inputAreaAt(x, y);
        const bool windowGesture = hit == impl_->titleMove ||
                                   std::find(impl_->resizeEdges.begin(), impl_->resizeEdges.end(),
                                             hit) != impl_->resizeEdges.end();
        if (view != impl_->views.end() && !windowGesture) {
            bool insideTranscript = false;
            for (Node *node = hit; node; node = node->parent())
                if (node == view->second->transcript) {
                    insideTranscript = true;
                    break;
                }
            if (!insideTranscript)
                view->second->transcript->clearTextSelection();
        }
    }
    if (touch && button == BTN_LEFT) {
        if (pressed && impl_->jumpOpen) {
            impl_->jumpTouchActive = true;
            impl_->jumpTouchDragged = false;
            impl_->jumpTouchX = x;
            impl_->jumpTouchY = impl_->jumpTouchLastY = y;
        } else if (!pressed && impl_->jumpTouchActive) {
            const bool dragged = impl_->jumpTouchDragged;
            impl_->jumpTouchActive = impl_->jumpTouchDragged = false;
            if (dragged) {
                impl_->cancelPointerCapture();
                return true;
            }
        }
    }
    return false;
}
void Ui::handlePointerMotion(float x, float y, bool touch) {
    if (touch && retiredTouch())
        return;
    if (!impl_->synchronizePointerInput(x, y, false))
        throw std::logic_error("Pointer motion cannot be dispatched during native layout");
    if (!touch)
        for (const auto &[id, view] : impl_->views)
            view->transcript->moveAutoscroll(y);
    if (!touch || !impl_->jumpOpen || !impl_->jumpTouchActive)
        return;
    if (!impl_->jumpTouchDragged) {
        if (std::max(std::abs(x - impl_->jumpTouchX), std::abs(y - impl_->jumpTouchY)) <
            8 * impl_->scale)
            return;
        impl_->jumpTouchDragged = true;
    }
    impl_->sidebar->scrollHintCandidates(impl_->jumpTouchLastY - y);
    impl_->jumpTouchLastY = y;
    impl_->jump->markLayoutDirty();
    impl_->refresh();
}
void Ui::beginPointerInteraction(float x, float y, bool preparePressGeometry) {
    if (!preparePressGeometry)
        for (const auto &[id, view] : impl_->views)
            view->transcript->cancelAutoscroll();
    const auto cancelTranscriptReveals = [&] {
        for (const auto &[id, view] : impl_->views)
            view->transcript->cancelFocusReveal();
    };
    cancelTranscriptReveals();
    const bool pendingReturn = impl_->jumpRestorePending;
    const bool previousIntent = impl_->pointerOwnsTranscriptViewport;
    // A keyboard-focus return must not move history underneath a newer pointer intent.
    impl_->pointerOwnsTranscriptViewport = true;
    struct RestorePointerIntent {
        bool &value;
        bool previous;
        ~RestorePointerIntent() { value = previous; }
    } restoreIntent{impl_->pointerOwnsTranscriptViewport, previousIntent};
    if (preparePressGeometry) {
        if (!impl_->synchronizePointerInput(x, y, true))
            throw std::logic_error("Pointer press cannot be dispatched during native layout");
    } else {
        impl_->retireHiddenPointerCapture();
        if (!impl_->synchronizeInput())
            throw std::logic_error("Pointer input cannot be dispatched during native layout");
        if (pendingReturn)
            impl_->retireHiddenPointerCapture();
    }
    if (pendingReturn)
        cancelTranscriptReveals();
    if (!impl_->jumpOpen && !impl_->paletteOpen && !impl_->pickerOpen() &&
        !impl_->dialogs->active() &&
        inside({impl_->sidebar->x(), impl_->sidebar->y(), impl_->sidebar->width(),
                impl_->sidebar->height()},
               x, y))
        impl_->sidebar->cancelHintScrollRestore();
}
void Ui::setWindowActions(WindowActions actions) { impl_->window = std::move(actions); }
void Ui::execute(std::string command) {
    if (impl_->scene->inLayout || impl_->inputSynchronizing ||
        currentUiPhase() == UiPhase::Layout || currentUiPhase() == UiPhase::Render) {
        impl_->pending.push_back(std::move(command));
        return;
    }
    if (!impl_->synchronizeInput()) {
        impl_->pending.push_back(std::move(command));
        return;
    }
    impl_->run(std::move(command));
    impl_->refresh();
}
void Ui::flush() {
    impl_->observeLocalResets();
    const std::string externalActive =
        impl_->model.activeBuffer != impl_->publishedActive ? impl_->model.activeBuffer : "";
    impl_->drainPending();
    impl_->editors.flush();
    const std::string previousBuffer = impl_->workspace.panes.at(impl_->workspace.focused).buffer;
    if (!externalActive.empty() && impl_->model.buffers.contains(externalActive))
        impl_->model.activeBuffer = externalActive;
    impl_->workspace.reconcile();
    impl_->validateTextInsertion();
    impl_->pruneViews();
    if (const auto buffer = impl_->model.buffers.find(impl_->model.activeBuffer);
        previousBuffer != impl_->model.activeBuffer && buffer != impl_->model.buffers.end()) {
        const auto last = impl_->lastServerBuffer.find(buffer->second.server);
        impl_->shellDirty |= impl_->selectedServer != buffer->second.server ||
                             last == impl_->lastServerBuffer.end() || last->second != buffer->first;
        impl_->selectedServer = buffer->second.server;
        impl_->lastServerBuffer[impl_->selectedServer] = buffer->first;
    }
    impl_->workspace.persist();
    impl_->persistShell();
    impl_->publishedActive = impl_->model.activeBuffer;
}
} // namespace blast
