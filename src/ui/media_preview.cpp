#include "media_preview.hpp"
#include "../model.hpp"
#include "../preview.hpp"
#include "../render/graphics.hpp"
#include "../theme/theme.hpp"
#include "media_player.hpp"
#include "presentation.hpp"
#include <GLES2/gl2.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <core/input/key_modifiers.h>
#include <core/text_clipboard.h>
#include <cstdio>
#include <fstream>
#include <map>
#include <optional>
#include <render/animation/animation_manager.h>
#include <render/animation/motion_service.h>
#include <render/codecs/codecs.h>
#include <render/core/image_decoder.h>
#include <render/core/image_resize.h>
#include <render/core/renderer.h>
#include <render/core/texture_manager.h>
#include <render/scene/input_dispatcher.h>
#include <set>
#include <tuple>
#include <ui/controls/box.h>
#include <ui/controls/button.h>
#include <ui/controls/image.h>
#include <ui/controls/input.h>
#include <ui/controls/label.h>
#include <ui/controls/select_popup_context.h>
#include <ui/controls/slider.h>
#include <ui/style.h>
#include <utility>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace blast {
namespace {
class PreviewInfoText final : public Input {
  public:
    std::string content;
    PreviewInfoText() {
        setMultiline(true);
        setOnChange([this](const std::string &) { setValue(content); });
        setOnKeyEvent([this](std::uint32_t sym, std::uint32_t modifiers) {
            if (modifiers == KeyMod::Ctrl && sym == XKB_KEY_a) {
                selectAll();
                return true;
            }
            const bool copy = modifiers == KeyMod::Ctrl && sym == XKB_KEY_c;
            const bool move = sym == XKB_KEY_Left || sym == XKB_KEY_Right || sym == XKB_KEY_Up ||
                              sym == XKB_KEY_Down || sym == XKB_KEY_Home || sym == XKB_KEY_End ||
                              sym == XKB_KEY_Page_Up || sym == XKB_KEY_Page_Down;
            return !copy && !move;
        });
    }
    void setContent(std::string text) {
        content = std::move(text);
        setValue(content);
    }
    void textInputApplyEdit(const TextInputEdit &) override {}
};
template <class T, class... Args> T *child(Node &parent, Args &&...args) {
    auto node = std::make_unique<T>(std::forward<Args>(args)...);
    auto *ptr = node.get();
    parent.addChild(std::move(node));
    return ptr;
}
PreviewKind urlKind(std::string_view url) {
    auto end = url.find_first_of("?#");
    std::string path(url.substr(0, end));
    std::transform(path.begin(), path.end(), path.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    auto dot = path.rfind('.');
    auto ext = dot == std::string::npos ? std::string_view{} : std::string_view(path).substr(dot);
    if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".gif" || ext == ".webp")
        return PreviewKind::Image;
    if (ext == ".mp3" || ext == ".ogg" || ext == ".opus" || ext == ".wav" || ext == ".flac" ||
        ext == ".m4a")
        return PreviewKind::Audio;
    if (ext == ".mp4" || ext == ".webm" || ext == ".mkv" || ext == ".mov")
        return PreviewKind::Video;
    return PreviewKind::Link;
}
std::string hostOf(std::string_view url) {
    auto start = url.find("://");
    if (start == url.npos)
        return {};
    auto host = url.substr(start + 3);
    return std::string(host.substr(0, host.find_first_of("/?#")));
}
void labelStyle(Label &label, float size, const TextFont &font, int lines = 1) {
    label.setUseMarkup(false);
    label.setMaxLines(lines);
    label.setFontFamily(font.family);
    label.setFontFeatures(font.features);
    label.setFontWeight(font.weight);
    label.setFontSize(size);
}
std::optional<DecodedRasterImage> readRaster(const PreviewAsset &asset, int target) {
    if (!asset.bytes || asset.bytes > 32ULL * 1024 * 1024)
        return std::nullopt;
    std::ifstream input(asset.path, std::ios::binary | std::ios::ate);
    if (!input || input.tellg() != static_cast<std::streamoff>(asset.bytes))
        return std::nullopt;
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(asset.bytes));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char *>(bytes.data()), bytes.size()))
        return std::nullopt;
    auto raster = PreviewService::raster(bytes);
    if (!raster || !raster->width || !raster->height ||
        static_cast<std::uint64_t>(raster->width) * raster->height > 16ULL * 1024 * 1024)
        return std::nullopt;
    auto decoded = decodeRasterImage(bytes.data(), bytes.size());
    if (!decoded || decoded->width != static_cast<int>(raster->width) ||
        decoded->height != static_cast<int>(raster->height) ||
        decoded->pixels.size() != static_cast<std::uint64_t>(decoded->width) * decoded->height * 4)
        return std::nullopt;
    if (target > 0 && std::max(decoded->width, decoded->height) > target) {
        const double factor =
            static_cast<double>(target) / std::max(decoded->width, decoded->height);
        const int w = std::max(1, static_cast<int>(decoded->width * factor));
        const int h = std::max(1, static_cast<int>(decoded->height * factor));
        auto resized = resizeToRgba(decoded->pixels.data(), decoded->width, decoded->height,
                                    ResizeSourceLayout::Rgba, w, h);
        if (resized.empty())
            return std::nullopt;
        return DecodedRasterImage{std::move(resized), w, h};
    }
    return std::move(*decoded);
}
std::shared_ptr<const DecodedRasterImage> readCardRaster(const PreviewAsset &asset, float scale) {
    auto still = readRaster(asset, std::clamp(static_cast<int>(240 * scale), 64, 512));
    return still ? std::make_shared<const DecodedRasterImage>(std::move(*still)) : nullptr;
}
bool loadRaster(Image &image, Renderer &renderer, const PreviewAsset &asset, int target = 0) {
    auto decoded = readRaster(asset, target);
    return decoded && image.setSourceRaw(renderer, decoded->pixels.data(), decoded->pixels.size(),
                                         decoded->width, decoded->height, 0, PixmapFormat::RGBA);
}
class GifPlayback {
  public:
    using Clock = std::chrono::steady_clock;

    ~GifPlayback() { reset(); }

    bool matches(const std::shared_ptr<const codecs::DecodedRasterAnimation> &gif) const {
        return source == gif && image && generation == image->gpuResourceGeneration();
    }

    void reset() {
        if (image && generation == image->gpuResourceGeneration()) {
            image->clear(*renderer);
            renderer->textureManager().unload(texture);
        }
        texture = {};
        image = nullptr;
        source.reset();
        deadline = {};
        frame = 0;
        loops = 0;
        finished = false;
    }

    bool load(Image &view, Renderer &r,
              const std::shared_ptr<const codecs::DecodedRasterAnimation> &gif) {
        reset();
        if (!gif)
            return false;
        texture = r.textureManager().loadFromRgba(gif->frames.front().rgba.data(), gif->width,
                                                  gif->height, false);
        if (!texture.valid())
            return false;
        image = &view;
        renderer = &r;
        generation = view.gpuResourceGeneration();
        source = gif;
        view.setExternalTexture(r, texture);
        return true;
    }

    std::shared_ptr<const DecodedRasterImage> still(std::size_t byteBudget) const {
        if (!source || source->frames[frame].rgba.size() > byteBudget)
            return {};
        return std::make_shared<const DecodedRasterImage>(
            DecodedRasterImage{source->frames[frame].rgba, source->width, source->height});
    }
    void rebind(Renderer &r) { renderer = &r; }
    void pause() { deadline = {}; }

    void tick(Clock::time_point now, bool animate, const std::function<bool()> &makeCurrent) {
        if (!source || source->frames.size() < 2 || generation != image->gpuResourceGeneration() ||
            (animate && finished) || (!animate && !frame && deadline == Clock::time_point{}))
            return;
        if (!inViewport()) {
            pause();
            return;
        }
        if (animate && now < deadline)
            return;
        if (!animate) {
            if (!frame || upload(0, makeCurrent)) {
                deadline = {};
                loops = 0;
                finished = false;
            }
            return;
        }
        if (deadline == Clock::time_point{}) {
            deadline = now + duration(frame);
            return;
        }
        auto next = frame;
        auto nextLoops = loops;
        auto nextDeadline = std::max(deadline, now - std::chrono::milliseconds(250));
        while (now >= nextDeadline) {
            if (next + 1 == source->frames.size()) {
                if (source->loops && nextLoops + 1 >= source->loops) {
                    finished = true;
                    break;
                }
                if (source->loops)
                    ++nextLoops;
                next = 0;
            } else {
                ++next;
            }
            nextDeadline += duration(next);
        }
        if (next == frame || upload(next, makeCurrent)) {
            loops = nextLoops;
            deadline = nextDeadline;
        } else {
            finished = false;
        }
    }

  private:
    bool inViewport() const {
        float left, top, right, bottom;
        Node::transformedBounds(image, left, top, right, bottom);
        for (const Node *node = image; node; node = node->parent()) {
            if (!node->visible() || node->opacity() <= 0)
                return false;
            if (node->clipChildren()) {
                float x, y, r, b;
                Node::transformedBounds(node, x, y, r, b);
                left = std::max(left, x);
                top = std::max(top, y);
                right = std::min(right, r);
                bottom = std::min(bottom, b);
            }
        }
        return left < right && top < bottom;
    }

    std::chrono::milliseconds duration(std::size_t index) const {
        return std::chrono::milliseconds(std::max(20u, source->frames[index].durationMs));
    }

    bool upload(std::size_t index, const std::function<bool()> &makeCurrent) {
        if (makeCurrent && !makeCurrent())
            return false;
        GLint binding = 0, unpack = 4;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpack);
        const bool ok = renderer->textureManager().updateSubImage(
            texture, source->frames[index].rgba.data(), 0, 0, source->width, source->height,
            TextureDataFormat::Rgba);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(binding));
        glPixelStorei(GL_UNPACK_ALIGNMENT, unpack);
        if (ok) {
            frame = index;
            image->markPaintDirty();
        }
        return ok;
    }

    TextureHandle texture;
    Image *image = nullptr;
    Renderer *renderer = nullptr;
    std::uint64_t generation = 0;
    std::shared_ptr<const codecs::DecodedRasterAnimation> source;
    Clock::time_point deadline{};
    std::size_t frame = 0;
    std::uint32_t loops = 0;
    bool finished = false;
};
std::string clockText(double seconds) {
    const auto n = static_cast<unsigned>(std::max(0., std::isfinite(seconds) ? seconds : 0.));
    char text[32];
    std::snprintf(text, sizeof text, "%u:%02u", n / 60, n % 60);
    return text;
}
bool isMedia(PreviewKind kind) { return kind == PreviewKind::Audio || kind == PreviewKind::Video; }
const char *mediaName(PreviewKind kind) { return kind == PreviewKind::Audio ? "audio" : "video"; }
std::string downloadPercent(const PreviewService::Progress &progress) {
    return std::to_string(progress.received * 100 / progress.total) + "%";
}
} // namespace

MediaPreviewPolicy mediaPreviewPolicy(const Model &model) {
    const auto &s = model.settings;
    return {s.linkPreviews,       s.imagePreviews,          s.mediaPreviews,    s.previewMaxHeight,
            s.previewMediaMaxMiB, s.previewMediaMaxSeconds, s.previewAllowLocal};
}
struct MediaPreviewController::Impl {
    struct Entry {
        std::string origin, url, host, title, imageUrl, error, server;
        PreviewKind kind = PreviewKind::Link;
        std::string original, description;
        PreviewRaster raster;
        double duration = 0;
        std::shared_ptr<const PreviewAsset> asset;
        std::shared_ptr<const codecs::DecodedRasterAnimation> gif;
        std::uint64_t ticket = 0, assetRevision = 0;
        std::optional<PreviewService::Progress> progress;
        std::shared_ptr<const DecodedRasterImage> thumbnail;
        std::uint64_t decodedRevision = 0;
        bool confirmedLink = false;
        bool pending = false, fetched = false, automaticAllowed = true, needsConsent = false;
        bool proxyBlocked = false;
        bool downloadCanceled = false;
        PreviewKind requestedKind = PreviewKind::Link;
        std::uint64_t lastUse = 0;
        unsigned attemptedKinds = 0, metadataImages = 0;
    };
    struct Overlay final : Node {
        Impl &state;
        InputArea *blocker, *panel;
        Box *background, *transferTrack, *transferFill;
        Image *image;
        LucideIcon *mediaIcon;
        Label *title, *status, *transferDetail;
        Button *dismiss, *play, *consent;
        PreviewInfoText *info;
        Slider *seek, *volume;
        Renderer *renderer = nullptr;
        TextureHandle texture{};
        GifPlayback gif;
        std::uint64_t uploadedRevision = 0;
        const PreviewAsset *shown = nullptr;
        float scale = 1;
        bool settingControls = false;
        float transferFraction = -1;
        bool transferFailed = false;
        explicit Overlay(Impl &s) : state(s) {
            setParticipatesInLayout(false);
            setZIndex(1100);
            setVisible(false);
            setHitTestVisible(false);
            blocker = child<InputArea>(*this);
            blocker->setFocusable(false);
            blocker->setTabStop(false);
            blocker->setOnClick([this](const auto &) { state.close(true); });
            blocker->setOnAxisHandler([](const auto &) { return true; });
            panel = child<InputArea>(*this);
            panel->setFocusable(false);
            panel->setTabStop(false);
            panel->setClipChildren(true);
            panel->setOnAxisHandler([](const auto &) { return true; });
            background = child<Box>(*panel);
            background->setHitTestVisible(false);
            image = child<Image>(*panel);
            image->setFit(ImageFit::Contain);
            image->setHitTestVisible(false);
            title = child<Label>(*panel);
            status = child<Label>(*panel);
            transferDetail = child<Label>(*panel);
            transferTrack = child<Box>(*panel);
            transferFill = child<Box>(*transferTrack);
            mediaIcon = child<LucideIcon>(*panel, "music");
            for (auto *box : {transferTrack, transferFill})
                box->setHitTestVisible(false);
            transferDetail->setHitTestVisible(false);
            mediaIcon->setHitTestVisible(false);
            transferDetail->setVisible(false);
            transferTrack->setVisible(false);
            info = child<PreviewInfoText>(*panel);
            info->inputArea()->setTabFocusKey("blastirc.media.info");
            info->setVisible(false);
            for (auto *label : {title, status})
                label->setHitTestVisible(false);
            dismiss = child<Button>(*panel);
            dismiss->setText("Close");
            dismiss->setOnClick([this] { state.close(true); });
            play = child<Button>(*panel);
            play->setText("Play");
            play->setOnClick([this] { state.player.playPause(); });
            dismiss->inputArea()->setTabFocusKey("blastirc.media.close");
            play->inputArea()->setTabFocusKey("blastirc.media.play");
            consent = child<Button>(*panel);
            consent->setVisible(false);
            consent->inputArea()->setTabFocusKey("blastirc.media.load-type");
            consent->setOnClick([this] { state.activate(state.overlayId); });
            for (auto *button : {dismiss, play, consent})
                button->setOpaqueSurface(true);
            seek = child<Slider>(*panel);
            seek->setRange(0, 0);
            seek->setOnValueChanged([this](double value) {
                if (!settingControls && seek->maxValue() > 0)
                    state.player.seek(value / seek->maxValue() * state.player.duration());
            });
            volume = child<Slider>(*panel);
            volume->setRange(0, 100);
            volume->setValue(100);
            volume->setOnValueChanged([this](double value) {
                if (!settingControls)
                    state.player.volume(value);
            });
        }
        void setDocked(bool docked) {
            blocker->setVisible(!docked);
            panel->setFocusOnPointerPress(!docked);
            for (auto *button : {dismiss, play, consent})
                button->inputArea()->setFocusOnPointerPress(!docked);
            for (auto *slider : {seek, volume})
                for (const auto &node : slider->children())
                    if (auto *area = dynamic_cast<InputArea *>(node.get()))
                        area->setFocusOnPointerPress(!docked);
        }
        ~Overlay() override { release(); }
        void release() {
            gif.reset();
            if (renderer) {
                image->clear(*renderer);
                if (texture.valid())
                    renderer->textureManager().unload(texture);
            }
            texture = {};
            shown = nullptr;
            uploadedRevision = 0;
        }
        void setTransferDetail(std::string text, float fraction = -1, bool failed = false) {
            transferDetail->setVisible(!text.empty());
            transferDetail->setText(std::move(text));
            transferFraction = fraction;
            transferTrack->setVisible(fraction >= 0);
            transferFailed = failed;
            markLayoutDirty();
        }
        void showTransfer(const Entry &entry) {
            const auto *kind = mediaName(entry.kind);
            dismiss->setText("Cancel");
            if (!entry.progress) {
                status->setText(entry.kind == PreviewKind::Audio ? "Audio queued" : "Video queued");
                setTransferDetail("Waiting to download…");
            } else if (const auto &p = *entry.progress; p.total && p.received >= p.total) {
                status->setText(std::string("Preparing ") + kind + "…");
                setTransferDetail({});
            } else if (p.total) {
                status->setText(std::string("Downloading ") + kind + " · " + downloadPercent(p));
                setTransferDetail(transferByteCount(p.received) + " of " +
                                      transferByteCount(p.total),
                                  static_cast<float>(p.received) / static_cast<float>(p.total));
            } else {
                status->setText(std::string("Downloading ") + kind);
                setTransferDetail(p.received ? transferByteCount(p.received) + " received"
                                             : "Waiting for data…");
            }
        }
        void doInvalidateGpuResources(Renderer &) override {
            texture = {};
            shown = nullptr;
            uploadedRevision = 0;
            renderer = nullptr;
        }
        void doRebindRenderer(Renderer &r) override {
            renderer = &r;
            gif.rebind(r);
        }
        void doLayout(Renderer &r) override {
            renderer = &r;
            blocker->setSize(width(), height());
            const bool docked = state.docked();
            const float margin = docked ? 0.f : std::min({16 * scale, width() / 8, height() / 8});
            const bool media = isMedia(state.overlayKind) && !state.showingInfo;
            const auto frame = state.player.frame();
            const bool compact =
                media && (state.overlayKind == PreviewKind::Audio || frame.empty());
            const float w = docked ? width()
                                   : std::max(0.f, std::min((compact ? 480 : 1000) * scale,
                                                          width() - 2 * margin));
            const bool stacked = compact && w < 400 * scale;
            const float desiredHeight = (compact ? (stacked ? 216 : 180) : 740) * scale;
            const float h =
                docked ? height() : std::max(0.f, std::min(desiredHeight, height() - 2 * margin));
            panel->setPosition((width() - w) / 2, (height() - h) / 2);
            panel->setSize(w, h);
            background->setSize(w, h);
            const auto fill = themeForegroundColor("surface_container_high");
            background->setFill(fill);
            const auto ink = themePairedForeground(fill, themeForegroundColor("on_surface"));
            background->setRadius(themeCornerRadius());
            const float pad = std::min((compact && !docked ? 16 : 12) * scale, w / 8);
            const float inner = std::max(0.f, w - 2 * pad);
            const float dismissWidth = std::min(80 * scale, inner);
            const auto &font = themeUiFont();
            labelStyle(*title, Style::fontSizeCaption * scale, font);
            labelStyle(*status, (docked ? 14.f : compact ? 18.f : Style::fontSizeCaption) * scale,
                       font);
            labelStyle(*transferDetail, Style::fontSizeCaption * scale, font, 3);
            status->setColor(
                transferFailed ? themePairedForeground(fill, themeForegroundColor("error")) : ink);
            title->setColor(ink);
            transferDetail->setColor(
                themePairedForeground(fill, themeForegroundColor("on_surface_variant")));
            mediaIcon->setVisible(media);
            mediaIcon->setName(state.overlayKind == PreviewKind::Audio ? "music" : "video");
            mediaIcon->setColor(themePairedForeground(fill, themeForegroundColor("primary")));
            mediaIcon->setSize(20 * scale, 20 * scale);
            mediaIcon->setPosition(pad, docked ? 8 * scale : pad + 6 * scale);
            const float titleInset = media ? 28 * scale : 0;
            title->setPosition(pad + titleInset, docked ? 10 * scale : pad + (media ? 7 * scale : 0));
            title->setMaxWidth(std::max(0.f, inner - dismissWidth - titleInset - 10 * scale));
            dismiss->setPosition(w - pad - dismissWidth, docked ? 6 * scale : pad);
            dismiss->setSize(dismissWidth, 32 * scale);
            status->setMaxWidth(inner);
            transferDetail->setMaxWidth(inner);
            const auto entry = state.entries.find(state.overlayId);
            const bool waiting = entry != state.entries.end() && entry->second.needsConsent;
            const float bottom = media || waiting ? 112 * scale : 40 * scale;
            image->setPosition(pad, 52 * scale);
            image->setSize(inner, std::max(0.f, h - 52 * scale - bottom));
            status->setPosition(
                pad, docked ? 32 * scale : compact ? 58 * scale : std::max(0.f, h - bottom));
            transferDetail->setPosition(pad, (docked ? 50 : 86) * scale);
            const float trackHeight = 4 * scale;
            transferTrack->setPosition(pad, (docked ? 66 : 112) * scale);
            transferTrack->setSize(inner, trackHeight);
            transferTrack->setRadius(trackHeight / 2);
            transferTrack->setFill(themeForegroundColor("surface_variant"));
            transferFill->setSize(inner * std::max(0.f, transferFraction), trackHeight);
            transferFill->setRadius(trackHeight / 2);
            transferFill->setFill(themePairedForeground(themeForegroundColor("surface_variant"),
                                                        themeForegroundColor("primary")));
            info->setPosition(pad, 52 * scale);
            info->setSize(inner, std::max(0.f, h - 104 * scale));
            info->setFontSize(14 * scale);
            if (state.showingInfo) {
                image->setVisible(false);
                status->setVisible(false);
                for (auto *control : {play, consent})
                    control->setVisible(false);
                seek->setVisible(false);
                volume->setVisible(false);
                Node::doLayout(r);
                return;
            }
            image->setVisible(!compact);
            status->setVisible(true);
            const bool playable = media && state.player.ready();
            play->setVisible(playable);
            seek->setVisible(playable);
            volume->setVisible(playable);
            consent->setVisible(waiting && state.mode(entry->second.kind) != PreviewMode::Off);
            const float controlY = std::max(0.f, h - (docked ? 36 : 48) * scale);
            consent->setPosition(pad, controlY);
            consent->setSize(std::min(inner, 240 * scale), 32 * scale);
            if (waiting)
                consent->setText(entry->second.kind == PreviewKind::Image   ? "Load image"
                                 : entry->second.kind == PreviewKind::Audio ? "Load audio"
                                 : entry->second.kind == PreviewKind::Video ? "Load video"
                                                                            : "Load link preview");
            play->setPosition(pad, controlY);
            play->setSize(std::min(80 * scale, inner), 32 * scale);
            seek->setPosition(stacked ? pad : pad + 92 * scale,
                              stacked ? std::max(0.f, controlY - 40 * scale) : controlY);
            seek->setSize(stacked ? inner : std::max(0.f, inner - 250 * scale), 32 * scale);
            const float volumeWidth = std::clamp(inner - 92 * scale, 0.f, 140 * scale);
            volume->setPosition(w - pad - volumeWidth, controlY);
            volume->setSize(volumeWidth, 32 * scale);
            for (auto *button : {dismiss, play, consent})
                button->setControlHeight(32 * scale);
            seek->setControlHeight(32 * scale);
            volume->setControlHeight(32 * scale);
            const auto gifSource = entry != state.entries.end() ? entry->second.gif : nullptr;
            if (state.overlayKind == PreviewKind::Image && state.overlayAsset &&
                shown != state.overlayAsset.get()) {
                release();
                renderer = &r;
                const bool loaded = gifSource ? gif.load(*image, r, gifSource)
                                              : loadRaster(*image, r, *state.overlayAsset);
                status->setText(loaded ? "Click outside or Escape to close"
                                       : "This image could not be decoded safely.");
                shown = state.overlayAsset.get();
            }
            if (!compact && media && !frame.empty() &&
                (!texture.valid() || uploadedRevision != state.player.frameRevision())) {
                // TextureManager mutates these GLES bindings; preserve the host renderer's state.
                GLint binding = 0, unpack = 4;
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
                glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpack);
                auto &textures = r.textureManager();
                if (!texture.valid())
                    texture = textures.createEmpty(state.player.width(), state.player.height(),
                                                   TextureDataFormat::Rgba);
                if (texture.valid() &&
                    textures.updateSubImage(texture, frame.data(), 0, 0, state.player.width(),
                                            state.player.height(), TextureDataFormat::Rgba)) {
                    image->setExternalTexture(r, texture);
                    image->markPaintDirty();
                    uploadedRevision = state.player.frameRevision();
                } else
                    status->setText("Video texture upload failed.");
                glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(binding));
                glPixelStorei(GL_UNPACK_ALIGNMENT, unpack);
            }
            Node::doLayout(r);
        }
    };
    Model &model;
    Node &host;
    Overlay *overlay;
    Node *audioDock = nullptr;
    InputDispatcher *dispatcher = nullptr;
    InputDispatcher::TabFocusSnapshot returnFocus;
    PreviewService service;
    MediaPlayer player;
    Label captionMeasure, siteMeasure;
    std::map<std::uint64_t, Entry> entries;
    std::map<std::uint64_t, std::uint64_t> tickets;
    std::function<void()> changed;
    std::uint64_t generation = 1, nextTicket = 1, overlayId = 0, clock = 0;
    PreviewKind overlayKind = PreviewKind::Image;
    std::shared_ptr<const PreviewAsset> overlayAsset;
    std::uint64_t directSourceId = 0;
    bool showingInfo = false;
    bool progressive = false;
    bool decodeChanged = false;
    bool windowActive = false;
    float viewportWidth = 0, viewportHeight = 0;
    double mediaLimit() const { return std::clamp(model.settings.previewMediaMaxSeconds, 1, 7200); }
    MediaPreviewPolicy policy;
    explicit Impl(Model &m, Node &root, std::string caBundle)
        : model(m), host(root), service(std::move(caBundle)), policy(currentPolicy()) {
        auto view = std::make_unique<Overlay>(*this);
        overlay = view.get();
        host.addChild(std::move(view));
    }
    bool docked() const { return overlay->parent() != &host; }
    bool owns(const Node *node) const {
        for (; node; node = node->parent())
            if (node == overlay)
                return true;
        return false;
    }
    void attach(Node &target) {
        auto *parent = overlay->parent();
        if (parent != &target) {
            target.addChild(parent->removeChild(overlay));
            overlay->setDocked(&target != &host);
            overlay->setPosition(0, 0);
            if (&target == &host)
                overlay->setSize(viewportWidth, viewportHeight);
        }
    }
    InputDispatcher::TabFocusSnapshot focusBeforeOpen() const {
        if (dispatcher && (!overlay->visible() || (docked() && !owns(dispatcher->focusedArea()))))
            return dispatcher->captureTabFocus();
        return returnFocus;
    }
    static float prepareCaption(Renderer &renderer, Label &caption, Label &site, const Entry &entry,
                                float width, float scale) {
        const float inner = std::max(1.f, width - 16 * scale);
        labelStyle(caption, Style::fontSizeCaption * scale, themeMessageFont(),
                   entry.confirmedLink ? 2 : 1);
        caption.setMaxWidth(inner);
        caption.setText(entry.title.empty() ? (entry.confirmedLink ? entry.host : entry.original)
                                            : entry.title);
        float siteHeight = 0;
        if (entry.confirmedLink) {
            const bool showSite = !entry.title.empty() && entry.title != entry.host;
            site.setVisible(showSite);
            if (showSite) {
                labelStyle(site, Style::fontSizeMini * scale, themeMessageFont());
                site.setMaxWidth(inner);
                site.setText(entry.host);
                site.measure(renderer);
                siteHeight = site.height() + 2 * scale;
            }
        }
        caption.measure(renderer);
        return std::max(24 * scale, siteHeight + caption.height() + 8 * scale);
    }
    MediaPreviewPolicy currentPolicy() const { return mediaPreviewPolicy(model); }
    PreviewMode mode(PreviewKind kind) const {
        if (kind == PreviewKind::Image)
            return model.settings.imagePreviews;
        if (kind == PreviewKind::Audio || kind == PreviewKind::Video)
            return model.settings.mediaPreviews;
        return model.settings.linkPreviews;
    }
    void notify() {
        if (changed)
            changed();
    }
    void cancel(Entry &entry) {
        if (entry.ticket) {
            service.cancel(entry.ticket);
            tickets.erase(entry.ticket);
        }
        entry.ticket = 0;
        entry.progress.reset();
        entry.pending = false;
    }
    struct CardPin {
        Node *node = nullptr;
        std::uint64_t id = 0;
        std::shared_ptr<const PreviewAsset> asset;
        GifPlayback *gif = nullptr;
    };
    std::vector<std::weak_ptr<CardPin>> cardPins;
    void refreshCards(std::uint64_t id) {
        for (const auto &weak : cardPins)
            if (const auto pin = weak.lock(); pin && pin->id == id)
                pin->node->markLayoutDirty();
    }
    void releaseCardPins(std::uint64_t id) {
        for (const auto &weak : cardPins)
            if (auto pin = weak.lock(); pin && pin->id == id) {
                pin->asset.reset();
                pin->gif->reset();
            }
    }
    bool pinned(std::uint64_t id) const {
        if (overlay->visible() && (overlayId == id || (overlayId == 0 && directSourceId == id)))
            return true;
        for (const auto &weak : cardPins)
            if (auto pin = weak.lock(); pin && pin->id == id) {
                bool visible = true;
                for (auto *node = pin->node; node; node = node->parent())
                    visible = visible && node->visible();
                if (visible)
                    return true;
            }
        return false;
    }
    bool prepareCapacity(Entry &requesting) {
        if (requesting.kind == PreviewKind::Link)
            return true;
        for (auto it = cardPins.begin(); it != cardPins.end();) {
            auto pin = it->lock();
            if (!pin) {
                it = cardPins.erase(it);
                continue;
            }
            bool visible = true;
            for (auto *node = pin->node; node; node = node->parent())
                visible = visible && node->visible();
            if (!visible)
                pin->asset.reset();
            ++it;
        }
        const auto wanted = requesting.kind == PreviewKind::Image
                                ? 32ULL * 1024 * 1024
                                : static_cast<std::uint64_t>(
                                      std::clamp(model.settings.previewMediaMaxMiB, 1, 512)) *
                                      1024 * 1024;
        for (;;) {
            const auto usage = service.usage();
            const bool filesFull =
                usage.assets + usage.pendingAssets + 1 > PreviewService::maxAssets;
            const bool bytesTight = wanted > PreviewService::maxAssetBytes - usage.bytes;
            if (!filesFull && !bytesTight)
                return true;
            auto oldest = entries.end();
            for (auto it = entries.begin(); it != entries.end(); ++it) {
                auto &entry = it->second;
                if (&entry == &requesting || pinned(it->first) || !entry.asset ||
                    entry.asset.use_count() != 1)
                    continue;
                if (oldest == entries.end() || entry.lastUse < oldest->second.lastUse)
                    oldest = it;
            }
            if (oldest != entries.end()) {
                releaseCardPins(oldest->first);
                oldest->second.asset.reset();
                oldest->second.assetRevision = 0;
                oldest->second.thumbnail.reset();
                oldest->second.gif.reset();
                oldest->second.decodedRevision = 0;
                oldest->second.fetched = false;
                continue;
            }
            // A size limit is an upper bound, not a reservation. Pinned assets remain
            // owned; the transport still enforces actual bytes at its atomic save.
            if (!filesFull && usage.bytes < PreviewService::maxAssetBytes)
                return true;
            requesting.error = "Preview cache is in use. Close another preview or try again after "
                               "downloads finish.";
            return false;
        }
    }
    void syncConsent(const Entry &entry) {
        overlay->consent->setVisible(entry.needsConsent && mode(entry.kind) != PreviewMode::Off);
        overlay->consent->setText(entry.kind == PreviewKind::Image   ? "Load image"
                                  : entry.kind == PreviewKind::Audio ? "Load audio"
                                  : entry.kind == PreviewKind::Video ? "Load video"
                                                                     : "Load link preview");
    }
    void request(std::uint64_t id, Entry &entry, bool explicitClick) {
        if (entry.pending || usesNetworkProxy(model, entry.server) ||
            mode(entry.kind) == PreviewMode::Off ||
            (!explicitClick &&
             (!entry.automaticAllowed || mode(entry.kind) != PreviewMode::Automatic)))
            return;
        const unsigned bit = 1U << static_cast<unsigned>(entry.kind);
        if (explicitClick) {
            entry.attemptedKinds = 0;
            entry.metadataImages = 0;
        }
        if ((entry.attemptedKinds & bit) != 0) {
            entry.error = "The server changed media types repeatedly. Click to retry.";
            return;
        }
        entry.attemptedKinds |= bit;
        if (!prepareCapacity(entry))
            return;
        entry.needsConsent = false;
        entry.downloadCanceled = false;
        entry.progress.reset();
        entry.requestedKind = entry.kind;
        entry.lastUse = ++clock;
        entry.error.clear();
        entry.ticket = nextTicket++;
        PreviewService::Request request{
            entry.ticket,
            generation,
            entry.url,
            entry.kind,
            static_cast<std::uint64_t>(std::clamp(model.settings.previewMediaMaxMiB, 1, 512)) *
                1024 * 1024,
            model.settings.previewAllowLocal};
        if (service.request(std::move(request)) != PreviewService::Admission::Queued) {
            entry.ticket = 0;
            entry.error = "Preview request unavailable.";
            return;
        }
        entry.pending = true;
        tickets[entry.ticket] = id;
    }
    void beginOpening() {
        if (model.settings.fx == FxLevel::Off || model.settings.reducedMotion ||
            !MotionService::instance().enabled() || !overlay->animationManager())
            return;
        auto *panel = overlay->panel;
        panel->setOpacity(.6f);
        overlay->animationManager()->animate(
            .6f, 1.f, 150, Easing::EaseOutCubic,
            [panel](float opacity) { panel->setOpacity(opacity); }, {}, panel);
    }
    void close(bool restore, bool preserveOpening = false) {
        const bool wasActive = overlay->visible();
        const bool wasDocked = docked();
        if (!preserveOpening) {
            if (auto *manager = overlay->animationManager())
                manager->cancelForOwner(overlay->panel);
            overlay->panel->setOpacity(1);
        }
        if (restore && wasActive && !showingInfo) {
            if (auto it = entries.find(overlayId); it != entries.end()) {
                auto &entry = it->second;
                entry.downloadCanceled = entry.pending && isMedia(entry.requestedKind);
                cancel(entry);
                if (entry.downloadCanceled)
                    refreshCards(overlayId);
            }
        }
        player.close();
        progressive = false;
        overlayAsset.reset();
        overlayId = 0;
        overlay->release();
        overlay->setVisible(false);
        overlay->setHitTestVisible(false);
        if (dispatcher && wasActive) {
            if (!wasDocked || owns(dispatcher->capturedArea()) ||
                owns(dispatcher->pendingTouchPressArea()))
                dispatcher->cancelPointerCapture();
            if (!wasDocked || owns(dispatcher->focusedArea())) {
                dispatcher->setFocus(nullptr);
                if (restore)
                    dispatcher->restoreTabFocus(std::move(returnFocus));
            }
        }
    }
    void show(std::uint64_t id, Entry &entry) {
        if (mode(entry.kind) == PreviewMode::Off ||
            (entry.kind == PreviewKind::Audio && !audioDock))
            return;
        const bool opening = !overlay->visible();
        const bool restoreDockFocus =
            dispatcher && !opening && (!docked() || owns(dispatcher->focusedArea()));
        auto focus = focusBeforeOpen();
        close(false, !opening);
        showingInfo = false;
        overlay->info->setVisible(false);
        attach(entry.kind == PreviewKind::Audio ? *audioDock : host);
        returnFocus = std::move(focus);
        overlayId = id;
        overlayKind = entry.kind;
        overlayAsset = entry.asset;
        auto heading = entry.title.empty() ? entry.host : entry.title;
        if (isMedia(entry.kind)) {
            if (entry.title.empty()) {
                const std::string_view origin(entry.origin);
                const auto path = origin.substr(0, origin.find_first_of("?#"));
                const auto slash = path.find_last_of('/');
                if (slash != path.npos && slash > path.find("://") + 2 && slash + 1 < path.size())
                    heading = path.substr(slash + 1);
            }
            heading.insert(0, entry.kind == PreviewKind::Audio ? "Audio · " : "Video · ");
        }
        overlay->title->setText(std::move(heading));
        overlay->dismiss->setText("Close");
        overlay->setTransferDetail({});
        overlay->status->setText(entry.error.empty() ? "Loading preview…" : entry.error);
        if (isMedia(entry.kind) && entry.pending)
            overlay->showTransfer(entry);
        syncConsent(entry);
        if (entry.asset && isMedia(entry.kind))
            player.load(entry.asset, mediaLimit());
        overlay->setVisible(true);
        overlay->setHitTestVisible(true);
        overlay->markLayoutDirty();
        if (dispatcher) {
            if (!docked())
                dispatcher->setFocus(
                    (entry.needsConsent ? overlay->consent : overlay->dismiss)->inputArea());
            else if (restoreDockFocus)
                dispatcher->restoreTabFocus(returnFocus);
        }
        if (opening && !docked())
            beginOpening();
    }
    void info(std::uint64_t id) {
        auto it = entries.find(id);
        if (it == entries.end())
            return;
        auto &entry = it->second;
        const bool opening = !overlay->visible();
        auto focus = focusBeforeOpen();
        close(false, !opening);
        attach(host);
        returnFocus = std::move(focus);
        overlayId = id;
        showingInfo = true;
        overlay->title->setText("Info");
        overlay->dismiss->setText("Close");
        overlay->setTransferDetail({});
        std::string text = entry.original;
        if (!entry.title.empty())
            text += "\n\n" + entry.title;
        if (!entry.description.empty())
            text += "\n" + entry.description;
        if (entry.asset) {
            text += "\n\nType: " + std::string(entry.kind == PreviewKind::Image   ? "Image"
                                               : entry.kind == PreviewKind::Audio ? "Audio"
                                                                                  : "Video");
            text += "\nSize: " + std::to_string(entry.asset->bytes) + " bytes";
            if (entry.url != entry.origin)
                text += "\nThumbnail URL: " + entry.url;
            if (entry.duration > 0)
                text += "\nDuration: " + std::to_string(entry.duration) + " seconds";
            if (entry.raster.width && entry.raster.height)
                text += "\nDimensions: " + std::to_string(entry.raster.width) + " × " +
                        std::to_string(entry.raster.height);
            if (entry.gif)
                text += entry.gif->frames.size() > 1 ? "\nPreview: animated GIF"
                        : entry.gif->truncated       ? "\nPreview: static first frame"
                                                     : "\nPreview: still GIF";
        }
        if (entry.kind == PreviewKind::Link && entry.fetched && entry.error.empty())
            text += "\n\nType: Web page";
        if (!entry.error.empty())
            text += "\n\n" + entry.error;
        overlay->info->setContent(text);
        overlay->info->setVisible(true);
        overlay->setVisible(true);
        overlay->setHitTestVisible(true);
        overlay->markLayoutDirty();
        if (dispatcher)
            dispatcher->setFocus(overlay->info->inputArea());
        if (opening)
            beginOpening();
    }
    void activate(std::uint64_t id) {
        auto it = entries.find(id);
        if (it == entries.end() || usesNetworkProxy(model, it->second.server))
            return;
        auto &entry = it->second;
        entry.lastUse = ++clock;
        if (overlay->visible() && docked() && overlayId == id && !entry.needsConsent &&
            (entry.pending || player.loaded()))
            return;
        if (entry.asset) {
            show(id, entry);
            return;
        }
        if (!entry.needsConsent && entry.fetched && entry.error.empty() &&
            entry.kind == PreviewKind::Link && entry.imageUrl.empty()) {
            info(id);
            return;
        }
        if (!entry.needsConsent && entry.fetched && entry.kind == PreviewKind::Link &&
            !entry.imageUrl.empty()) {
            if (mode(PreviewKind::Image) == PreviewMode::Off)
                return;
            cancel(entry);
            entry.url = entry.imageUrl;
            entry.kind = PreviewKind::Image;
            entry.fetched = false;
        }
        request(id, entry, true);
        show(id, entry);
        notify();
    }
};

MediaPreviewController::MediaPreviewController(Model &model, Node &host, std::string caBundle)
    : impl_(std::make_unique<Impl>(model, host, std::move(caBundle))) {}
MediaPreviewController::~MediaPreviewController() {
    invalidate();
    impl_->overlay->parent()->removeChild(impl_->overlay);
}
void MediaPreviewController::setInputDispatcher(InputDispatcher &dispatcher) {
    impl_->dispatcher = &dispatcher;
}
void MediaPreviewController::setChanged(std::function<void()> callback) {
    impl_->changed = std::move(callback);
}
void MediaPreviewController::setAudioDock(Node *pane) {
    auto &s = *impl_;
    if (s.audioDock != pane) {
        if (s.docked()) {
            s.close(true);
            s.attach(s.host);
        }
        s.audioDock = pane;
    }
}
float MediaPreviewController::layoutAudioDock(Node &pane, float x, float y, float width,
                                              float maxHeight, float scale) {
    auto &s = *impl_;
    if (!s.docked() || s.overlay->parent() != &pane || !active())
        return 0;
    const float height = std::min((width < 400 * scale ? 148 : 112) * scale, maxHeight);
    s.overlay->setPosition(x, y);
    s.overlay->setSize(width, height);
    return height;
}
void MediaPreviewController::invalidate() {
    auto &s = *impl_;
    ++s.generation;
    s.service.cancelAll();
    s.tickets.clear();
    s.entries.clear();
    s.decodeChanged = false;
    s.close(false);
    s.policy = s.currentPolicy();
    for (const auto &weak : s.cardPins)
        if (auto pin = weak.lock()) {
            pin->asset.reset();
            pin->gif->reset();
        }
}
void MediaPreviewController::retainMessages(std::span<const std::uint64_t> ids) {
    auto &s = *impl_;
    std::set<std::uint64_t> keep(ids.begin(), ids.end());
    if (s.directSourceId && !keep.contains(s.directSourceId))
        bind(0, {}, false);
    for (auto it = s.entries.begin(); it != s.entries.end();) {
        if (it->first && !keep.contains(it->first)) {
            if (s.overlayId == it->first)
                s.close(false);
            s.releaseCardPins(it->first);
            s.cancel(it->second);
            it = s.entries.erase(it);
        } else
            ++it;
    }
}
void MediaPreviewController::bind(std::uint64_t id, std::string_view url, bool readable,
                                  bool automaticAllowed, const std::string &server) {
    auto &s = *impl_;
    auto retire = [&] {
        s.releaseCardPins(id);
        if (s.overlay->visible() && s.overlayId == id)
            s.close(false);
        if (auto it = s.entries.find(id); it != s.entries.end()) {
            s.cancel(it->second);
            s.entries.erase(it);
        }
        if (id && s.directSourceId == id) {
            if (s.overlay->visible() && s.overlayId == 0)
                s.close(false);
            if (auto it = s.entries.find(0); it != s.entries.end()) {
                s.cancel(it->second);
                s.entries.erase(it);
            }
            s.directSourceId = 0;
        }
    };
    if (!readable || url.empty()) {
        retire();
        return;
    }
    auto normalized = PreviewService::url(url, s.model.settings.previewAllowLocal);
    if (!normalized) {
        retire();
        return;
    }
    auto it = s.entries.find(id);
    if (it != s.entries.end() && it->second.origin == *normalized &&
        it->second.automaticAllowed == automaticAllowed && it->second.server == server)
        return;
    retire();
    if (s.entries.size() >= 256) {
        auto old = s.entries.end();
        for (auto candidate = s.entries.begin(); candidate != s.entries.end(); ++candidate)
            if (!s.pinned(candidate->first) &&
                (old == s.entries.end() || candidate->second.lastUse < old->second.lastUse))
                old = candidate;
        if (old == s.entries.end())
            return;
        s.cancel(old->second);
        s.entries.erase(old);
    }
    auto &entry = s.entries[id];
    entry.original = std::string(url);
    entry.origin = *normalized;
    entry.url = *normalized;
    entry.host = hostOf(entry.origin);
    entry.kind = urlKind(entry.url);
    entry.automaticAllowed = automaticAllowed;
    entry.server = server;
    entry.proxyBlocked = usesNetworkProxy(s.model, server);
    s.request(id, entry, false);
}
float MediaPreviewController::measure(Renderer &renderer, std::uint64_t id, float width,
                                      float scale) const {
    auto &s = *impl_;
    auto it = s.entries.find(id);
    if (it == s.entries.end() || it->second.proxyBlocked ||
        s.mode(it->second.kind) == PreviewMode::Off || width <= 0)
        return 0;
    auto &entry = it->second;
    if (entry.kind == PreviewKind::Link)
        return 0;
    if (entry.confirmedLink) {
        if (entry.kind != PreviewKind::Image || !entry.asset || entry.pending ||
            entry.needsConsent || !entry.error.empty())
            return 0;
        if (!entry.gif && entry.decodedRevision != entry.assetRevision) {
            entry.decodedRevision = entry.assetRevision;
            entry.thumbnail = readCardRaster(*entry.asset, scale);
            if (!entry.thumbnail) {
                entry.error = "Image decode failed.";
                s.decodeChanged = true;
            }
        }
        if (!entry.gif && !entry.thumbnail)
            return 0;
    }
    const auto &raster = it->second.raster;
    const float thumbWidth = std::min(width, 320 * scale);
    const float limit = std::clamp(s.model.settings.previewMaxHeight, 64, 240) * scale;
    const float desired =
        raster.width && raster.height ? thumbWidth * raster.height / raster.width : 96 * scale;
    const float caption =
        entry.confirmedLink || replacesUrl(id)
            ? s.prepareCaption(renderer, s.captionMeasure, s.siteMeasure, entry, thumbWidth, scale)
            : 0;
    return std::clamp(desired, std::min(64 * scale, limit), limit) + caption + 8 * scale;
}
bool MediaPreviewController::openUrl(std::string_view url, std::uint64_t messageId,
                                     const std::string &server) {
    auto &s = *impl_;
    if (usesNetworkProxy(s.model, server)) {
        s.model.status = "Previews are disabled for proxied networks.";
        return true;
    }
    const auto kind = urlKind(url);
    if (kind == PreviewKind::Link || s.mode(kind) == PreviewMode::Off ||
        (kind == PreviewKind::Audio && !s.audioDock))
        return false;
    bind(0, url, true, false, server);
    auto it = s.entries.find(0);
    if (it == s.entries.end())
        return false;
    s.directSourceId = messageId;
    s.activate(0);
    return true;
}
void MediaPreviewController::close() { impl_->close(true); }
bool MediaPreviewController::active() const { return impl_->overlay->visible(); }
bool MediaPreviewController::modalActive() const { return active() && !impl_->docked(); }
bool MediaPreviewController::ready(std::uint64_t id) const {
    auto it = impl_->entries.find(id);
    return it != impl_->entries.end() && static_cast<bool>(it->second.asset);
}
bool MediaPreviewController::replacesUrl(std::uint64_t id) const {
    auto it = impl_->entries.find(id);
    if (it == impl_->entries.end() || impl_->mode(it->second.kind) == PreviewMode::Off)
        return false;
    const auto &entry = it->second;
    if (entry.confirmedLink || !entry.error.empty() || entry.pending || entry.needsConsent)
        return false;
    if (entry.kind == PreviewKind::Image)
        return entry.asset && entry.raster.width && entry.raster.height;
    if (entry.kind == PreviewKind::Audio || entry.kind == PreviewKind::Video)
        return static_cast<bool>(entry.asset);
    return false;
}
bool MediaPreviewController::canLoadPreview(std::uint64_t id, std::string_view url) const {
    const auto &s = *impl_;
    if (s.policy != s.currentPolicy())
        return false;
    const auto it = s.entries.find(id);
    if (it == s.entries.end())
        return false;
    const auto &entry = it->second;
    if (usesNetworkProxy(s.model, entry.server) || entry.original != url || entry.pending ||
        entry.asset ||
        (entry.kind != PreviewKind::Link && !entry.confirmedLink &&
         entry.requestedKind != PreviewKind::Link))
        return false;
    if (entry.needsConsent)
        return s.mode(entry.kind) == PreviewMode::Click;
    if (!entry.error.empty())
        return false;
    if (entry.kind == PreviewKind::Link && entry.fetched && !entry.imageUrl.empty())
        return s.mode(PreviewKind::Link) != PreviewMode::Off &&
               s.mode(PreviewKind::Image) == PreviewMode::Click;
    return entry.kind == PreviewKind::Link && s.mode(entry.kind) == PreviewMode::Click &&
           !entry.fetched;
}
bool MediaPreviewController::loadPreview(std::uint64_t id, std::string_view url) {
    if (!canLoadPreview(id, url))
        return false;
    impl_->activate(id);
    return true;
}
bool MediaPreviewController::pending(std::uint64_t id) const {
    const auto &s = *impl_;
    const auto entry = s.entries.find(id);
    return entry != s.entries.end() && entry->second.pending && !entry->second.proxyBlocked;
}
std::string_view MediaPreviewController::error(std::uint64_t id) const {
    auto it = impl_->entries.find(id);
    return it == impl_->entries.end() ? std::string_view{} : it->second.error;
}
void MediaPreviewController::setWindowActive(bool active) {
    const bool wasActive = std::exchange(impl_->windowActive, active);
    if (!wasActive || active)
        return;
    for (const auto &weak : impl_->cardPins)
        if (const auto pin = weak.lock())
            pin->gif->pause();
    impl_->overlay->gif.pause();
}
void MediaPreviewController::update(float width, float height, float scale,
                                    const std::function<bool()> &makeCurrent) {
    auto &s = *impl_;
    if (s.model.settings.fx == FxLevel::Off || s.model.settings.reducedMotion ||
        !MotionService::instance().enabled()) {
        if (auto *manager = s.overlay->animationManager())
            manager->cancelForOwner(s.overlay->panel);
        s.overlay->panel->setOpacity(1);
    }
    if (std::exchange(s.decodeChanged, false))
        s.notify();
    if (s.policy != s.currentPolicy()) {
        invalidate();
        s.notify();
    }
    bool proxyChanged = false;
    for (auto &[id, entry] : s.entries) {
        const bool block = usesNetworkProxy(s.model, entry.server);
        if (block == entry.proxyBlocked)
            continue;
        proxyChanged = true;
        entry.proxyBlocked = block;
        if (!block) {
            s.request(id, entry, false);
            continue;
        }
        if (s.overlay->visible() && s.overlayId == id)
            s.close(false);
        s.releaseCardPins(id);
        s.cancel(entry);
        Impl::Entry clean;
        clean.original = std::move(entry.original);
        clean.origin = std::move(entry.origin);
        clean.url = clean.origin;
        clean.host = std::move(entry.host);
        clean.server = std::move(entry.server);
        clean.kind = urlKind(clean.url);
        clean.automaticAllowed = entry.automaticAllowed;
        clean.lastUse = entry.lastUse;
        clean.proxyBlocked = true;
        entry = std::move(clean);
    }
    if (proxyChanged)
        s.notify();
    s.viewportWidth = std::max(0.f, width);
    s.viewportHeight = std::max(0.f, height);
    if (!s.docked())
        s.overlay->setSize(s.viewportWidth, s.viewportHeight);
    s.overlay->scale = std::max(.1f, scale);
    for (auto &result : s.service.poll()) {
        if (result.generation != s.generation)
            continue;
        auto ticket = s.tickets.find(result.id);
        if (ticket == s.tickets.end())
            continue;
        auto it = s.entries.find(ticket->second);
        s.tickets.erase(ticket);
        if (it == s.entries.end())
            continue;
        auto &entry = it->second;
        entry.pending = false;
        entry.ticket = 0;
        entry.progress.reset();
        entry.fetched = true;
        entry.error = std::move(result.error);
        if (result.kind == PreviewKind::Unsupported && entry.error.empty())
            entry.error = "Unsupported preview content type.";
        if (!result.metadata.title.empty())
            entry.title = std::move(result.metadata.title);
        if (result.kind == PreviewKind::Link) {
            entry.confirmedLink = true;
            entry.imageUrl = std::move(result.metadata.imageUrl);
        }
        entry.asset = std::move(result.asset);
        entry.gif = std::move(result.gif);
        entry.thumbnail.reset();
        entry.decodedRevision = 0;
        entry.raster = std::move(result.raster);
        if (!result.metadata.description.empty())
            entry.description = std::move(result.metadata.description);
        entry.assetRevision = result.id;
        const auto previousKind = entry.requestedKind;
        if (result.kind != PreviewKind::Unsupported)
            entry.kind = result.kind;
        if (!entry.asset && entry.error.empty() && entry.kind != previousKind) {
            // A response classification is not consent to fetch its different type.
            s.request(it->first, entry, false);
            if (!entry.pending && entry.error.empty()) {
                entry.needsConsent = s.mode(entry.kind) != PreviewMode::Off;
                entry.error =
                    entry.needsConsent
                        ? "The server returned another content type. Choose Load to fetch it."
                        : "The server returned a content type disabled in preview settings.";
            }
        } else if (entry.kind == PreviewKind::Link && !entry.imageUrl.empty() &&
                   entry.automaticAllowed && s.mode(PreviewKind::Image) == PreviewMode::Automatic) {
            if (entry.metadataImages >= 4)
                entry.error = "Too many nested metadata images. Click to retry.";
            else {
                ++entry.metadataImages;
                if (entry.url != entry.imageUrl)
                    entry.attemptedKinds = 0;
                entry.url = entry.imageUrl;
                entry.kind = PreviewKind::Image;
                entry.fetched = false;
                s.request(it->first, entry, false);
            }
        }
        if (s.overlay->visible() && s.overlayId == it->first && !s.showingInfo) {
            if (entry.asset && ((s.progressive && s.player.loaded()) ||
                                (s.docked() && entry.kind == PreviewKind::Audio))) {
                s.overlayAsset = entry.asset;
                s.overlay->dismiss->setText("Close");
                s.overlay->setTransferDetail({});
                if (!s.progressive || !s.player.loaded()) {
                    s.progressive = false;
                    s.player.load(entry.asset, s.mediaLimit());
                }
            } else if (entry.asset || entry.needsConsent ||
                       (entry.pending && isMedia(entry.kind) && s.overlayKind != entry.kind))
                s.show(it->first, entry);
            else if (!entry.error.empty())
                s.overlay->status->setText(entry.error);
            else if (entry.kind == PreviewKind::Link && !entry.pending)
                s.info(it->first);
        }
        s.notify();
    }
    if (const auto progress = s.tickets.empty() ? std::nullopt : s.service.progress()) {
        const auto ticket = s.tickets.find(progress->id);
        const auto it =
            ticket == s.tickets.end() ? s.entries.end() : s.entries.find(ticket->second);
        if (it != s.entries.end()) {
            auto &entry = it->second;
            if (!entry.progress || entry.progress->received != progress->received ||
                entry.progress->total != progress->total) {
                entry.progress = progress;
                if (s.overlay->visible() && s.overlayId == it->first && !s.showingInfo)
                    s.overlay->showTransfer(entry);
                s.refreshCards(it->first);
            }
        }
    }
    const bool overlayActive = active();
    const bool modal = modalActive();
    if (s.windowActive) {
        const auto now = GifPlayback::Clock::now();
        const bool animate = s.model.settings.fx != FxLevel::Off &&
                             !s.model.settings.reducedMotion && MotionService::instance().enabled();
        for (const auto &weak : s.cardPins)
            if (const auto pin = weak.lock(); pin && pin->asset) {
                if (modal)
                    pin->gif->pause();
                else
                    pin->gif->tick(now, animate, makeCurrent);
            }
        if (modal)
            s.overlay->gif.tick(now, animate, makeCurrent);
    }
    if (overlayActive) {
        const bool wasReady = s.player.ready();
        s.player.poll();
        const auto it = s.entries.find(s.overlayId);
        if (!s.showingInfo && isMedia(s.overlayKind) && it != s.entries.end() &&
            !it->second.needsConsent) {
            auto &entry = it->second;
            if (entry.pending && !s.progressive && entry.progress && entry.progress->download &&
                entry.progress->received >= 16 * 1024) {
                s.progressive = true;
                s.player.loadProgressive(entry.progress->download, s.mediaLimit());
            }
            if (s.progressive && !entry.error.empty()) {
                s.player.close();
                s.progressive = false;
            } else if (s.progressive && entry.asset && !s.player.error().empty()) {
                s.progressive = false;
                s.player.load(entry.asset, s.mediaLimit());
            }
            const bool ready = s.player.ready();
            if (entry.pending && !ready) {
                if (wasReady)
                    s.overlay->showTransfer(entry);
                return;
            }
            const auto duration = s.player.duration();
            if (duration > 0)
                entry.duration = duration;
            if (!entry.error.empty() || !s.player.error().empty()) {
                if (!s.overlay->transferFailed) {
                    const bool download = !entry.error.empty();
                    const auto *kind = s.overlayKind == PreviewKind::Audio ? "Audio" : "Video";
                    s.overlay->dismiss->setText("Close");
                    const auto *reason = download ? " download failed" : " could not be played";
                    s.overlay->status->setText(std::string(kind) + reason);
                    s.overlay->setTransferDetail(download ? entry.error : s.player.error(), -1,
                                                 true);
                }
            } else if (ready) {
                const double position = s.player.position();
                const char *phase = " · Volume";
                if (s.player.buffering())
                    phase = " · Buffering…";
                else if (position < 1 && s.player.paused())
                    phase = " · Ready to play";
                else if (entry.pending)
                    phase = " · Downloading";
                s.overlay->status->setText(clockText(position) + " / " +
                                           (duration > 0 ? clockText(duration) : "--:--") + phase);
            } else {
                s.overlay->status->setText(std::string("Preparing ") + mediaName(s.overlayKind) +
                                           "…");
            }
            s.overlay->play->setText(s.player.paused() ? "Play" : "Pause");
            s.overlay->play->setEnabled(ready);
            s.overlay->settingControls = true;
            s.overlay->seek->setEnabled(ready && !entry.pending && duration > 0);
            // Whole ticks avoid the slider's small-change cutoff even for very short clips.
            // Give short clips at least 20 steps and keep long clips' arrow step near 100 ms.
            const double ticks = duration > 0 ? std::max(20., std::ceil(duration * 10)) : 0;
            s.overlay->seek->setRange(0, ticks);
            if (!s.overlay->seek->dragging())
                s.overlay->seek->setValue(ticks > 0 ? s.player.position() / duration * ticks : 0);
            if (!s.overlay->volume->dragging())
                s.overlay->volume->setValue(s.player.volume());
            s.overlay->settingControls = false;
            s.overlay->markLayoutDirty();
        }
    }
}
bool MediaPreviewController::handleKey(const InputArea::KeyData &key) {
    if (!modalActive())
        return false;
    if (!key.preedit && key.pressed && key.sym == XKB_KEY_Escape) {
        close();
        return true;
    }
    if (!key.preedit && key.pressed &&
        (key.sym == XKB_KEY_Tab || key.sym == XKB_KEY_ISO_Left_Tab) && impl_->dispatcher) {
        impl_->dispatcher->cycleTabFocusInSubtree(
            impl_->overlay, key.sym == XKB_KEY_ISO_Left_Tab || (key.modifiers & KeyMod::Shift));
        return true;
    }
    if (impl_->dispatcher)
        impl_->dispatcher->keyEvent(key.sym, key.utf32, key.modifiers, key.pressed, key.preedit);
    return true;
}

struct MediaPreviewCard::Impl {
    MediaPreviewController &controller;
    std::uint64_t id = 0;
    Box *background;
    Image *image;
    InputArea *thumbnailAction;
    Label *status, *caption;
    std::function<void(std::string, std::uint64_t)> openLink;
    std::function<bool(std::uint64_t)> isReadable;
    LucideIcon *typeIcon;
    std::shared_ptr<int> alive = std::make_shared<int>(0);
    std::uint64_t shownRevision = 0;
    GifPlayback gif;
    std::shared_ptr<MediaPreviewController::Impl::CardPin> visibleAsset;
    std::shared_ptr<const DecodedRasterImage> raster;
    float scale = 1;
    std::optional<Color> backdrop;
    bool web = false;
    std::uint64_t inkThemeRevision = 0;
    explicit Impl(MediaPreviewController &c, Node &owner) : controller(c) {
        visibleAsset = std::make_shared<MediaPreviewController::Impl::CardPin>();
        visibleAsset->node = &owner;
        visibleAsset->gif = &gif;
        controller.impl_->cardPins.push_back(visibleAsset);
        background = child<Box>(owner);
        background->setHitTestVisible(false);
        image = child<Image>(owner);
        image->setFit(ImageFit::Contain);
        image->setHitTestVisible(false);
        thumbnailAction = child<InputArea>(owner);
        thumbnailAction->setFocusable(true);
        thumbnailAction->setTabStop(true);
        thumbnailAction->setAcceptedButtons(InputArea::buttonMask({BTN_LEFT, BTN_RIGHT}));
        thumbnailAction->setTooltip(
            "Open preview; Ctrl+click to open externally; right-click for Info and Copy Link");
        thumbnailAction->setOnClick([this](const auto &pointer) {
            if (pointer.button == BTN_RIGHT)
                menu(pointer);
            else
                activate(pointer.button == BTN_LEFT && (pointer.modifiers & KeyMod::Ctrl));
        });
        thumbnailAction->setOnKeyDown([this](const auto &key) {
            if (key.preedit)
                return;
            if (key.sym == XKB_KEY_Menu ||
                (key.sym == XKB_KEY_F10 && key.modifiers == KeyMod::Shift))
                menu({});
            else if (key.sym == XKB_KEY_Return || key.sym == XKB_KEY_space)
                activate();
        });
        status = child<Label>(*thumbnailAction);
        status->setHitTestVisible(false);
        caption = child<Label>(*thumbnailAction);
        caption->setHitTestVisible(false);
        auto icon = std::make_unique<LucideIcon>("link");
        typeIcon = icon.get();
        typeIcon->setHitTestVisible(false);
        owner.addChild(std::move(icon));
    }
    void paintInk(Color fill) {
        const auto base = backdrop ? *backdrop : themeConversationBackdrop();
        const auto plate = lerpColor(base, fill, fill.a);
        const auto ink = themePairedForeground(plate, themeForegroundColor("on_surface"));
        caption->setColor(ink);
        status->setColor(
            web ? themePairedForeground(plate, themeForegroundColor("on_surface_variant")) : ink);
        if (!web)
            typeIcon->setColor(ink);
        inkThemeRevision = themeRevision();
    }
    bool readable(std::uint64_t message) {
        auto &state = *controller.impl_;
        if (state.policy != state.currentPolicy()) {
            controller.invalidate();
            return false;
        }
        if (isReadable && !isReadable(message)) {
            controller.bind(message, {}, false);
            return false;
        }
        const auto entry = state.entries.find(message);
        return entry != state.entries.end() && state.mode(entry->second.kind) != PreviewMode::Off;
    }
    void activate(bool external = false) {
        const auto message = id;
        if (!readable(message))
            return;
        if (!external)
            controller.impl_->activate(message);
        else if (openLink)
            openLink(controller.impl_->entries.at(message).original, message);
    }
    void menu(std::optional<InputArea::PointerData> pointer) {
        if (!readable(id))
            return;
        auto *context = thumbnailAction->popupContext();
        auto &state = *controller.impl_;
        auto entry = state.entries.find(id);
        if (!context || entry == state.entries.end())
            return;
        SelectPopupContext::DropdownRequest request;
        float left, top, right, bottom;
        Node::transformedBounds(thumbnailAction, left, top, right, bottom);
        request.anchorX = int(pointer ? pointer->sceneX : left);
        request.anchorY = int(pointer ? pointer->sceneY : top);
        request.anchorWidth = pointer ? 1 : std::max(1, int(right - left));
        request.anchorHeight = pointer ? 1 : std::max(1, int(bottom - top));
        request.pointerContextMenu = pointer.has_value();
        request.inputSerial =
            pointer ? std::optional<std::uint32_t>(pointer->serial) : std::nullopt;
        request.menuWidth = 200 * scale;
        request.fontSize = 14 * scale;
        request.font = themeUiFont();
        ContextMenuEntry info;
        info.label = "Info";
        info.value = 0;
        ContextMenuEntry copy;
        copy.label = "Copy Link";
        copy.value = 1;
        copy.enabled = Input::textClipboard() != nullptr;
        request.menu = {info, copy};
        ContextMenuEntry open;
        open.label = "Open Link";
        open.value = 2;
        open.enabled = static_cast<bool>(openLink);
        request.menu.push_back(std::move(open));
        const auto generation = state.generation, message = id;
        const auto original = entry->second.original;
        std::weak_ptr<int> guard = alive;
        context->openSelectDropdown(
            request, {
                         .onSelect =
                             [this, guard, generation, message, original](std::size_t choice) {
                                 if (guard.expired())
                                     return;
                                 auto &state = *controller.impl_;
                                 auto entry = state.entries.find(message);
                                 if (generation != state.generation ||
                                     entry == state.entries.end() ||
                                     entry->second.original != original)
                                     return;
                                 if (!readable(message))
                                     return;
                                 if (choice == 0)
                                     state.info(message);
                                 else if (choice == 1 && Input::textClipboard())
                                     Input::textClipboard()->setClipboardText(original);
                                 else if (choice == 2 && openLink)
                                     openLink(original, message);
                             },
                         .onDismiss = {},
                     });
    }
};
MediaPreviewCard::MediaPreviewCard(MediaPreviewController &controller)
    : impl_(std::make_unique<Impl>(controller, *this)) {
    setClipChildren(true);
}
void MediaPreviewCard::setOpenLink(std::function<void(std::string, std::uint64_t)> callback) {
    impl_->openLink = std::move(callback);
}
void MediaPreviewCard::setReadable(std::function<bool(std::uint64_t)> callback) {
    impl_->isReadable = std::move(callback);
}
void MediaPreviewCard::setBackdrop(Color backdrop) {
    auto &s = *impl_;
    if (s.backdrop == backdrop && s.inkThemeRevision == themeRevision())
        return;
    s.backdrop = backdrop;
    s.paintInk(themeSurfaceColor("surface_container"));
}
MediaPreviewCard::~MediaPreviewCard() = default;
void MediaPreviewCard::doRebindRenderer(Renderer &renderer) { impl_->gif.rebind(renderer); }
void MediaPreviewCard::bind(std::uint64_t id, std::string_view url, bool readable,
                            bool automaticAllowed, const std::string &server) {
    if (impl_->id != id || !readable) {
        impl_->shownRevision = 0;
        impl_->gif.reset();
        impl_->visibleAsset->asset.reset();
        impl_->raster.reset();
    }
    impl_->visibleAsset->id = id;
    impl_->id = id;
    impl_->thumbnailAction->setTabFocusKey("blastirc.media.thumbnail." + std::to_string(id));
    impl_->controller.bind(id, url, readable, automaticAllowed, server);
    markLayoutDirty();
}
float MediaPreviewCard::measure(Renderer &renderer, float width, float scale) const {
    return impl_->controller.measure(renderer, impl_->id, width, scale);
}
void MediaPreviewCard::sync(Renderer &renderer, float width, float scale) {
    impl_->scale = scale;
    setSize(width, measure(renderer, width, scale));
    setVisible(height() > 0);
    setHitTestVisible(height() > 0);
    if (!visible())
        impl_->visibleAsset->asset.reset();
    markLayoutDirty();
}
std::optional<LoadedPreviewPaint> MediaPreviewCard::loadedPaint(std::size_t byteBudget) const {
    const auto &s = *impl_;
    const auto &controller = *s.controller.impl_;
    if (!visible() || !s.background->visible() || !s.image->visible() || !s.image->hasImage() ||
        controller.policy != controller.currentPolicy())
        return {};
    const auto found = controller.entries.find(s.id);
    if (found == controller.entries.end())
        return {};
    const auto &entry = found->second;
    if (!entry.asset || entry.asset != s.visibleAsset->asset || entry.kind != PreviewKind::Image ||
        entry.assetRevision != s.shownRevision || entry.pending || entry.needsConsent ||
        !entry.error.empty() || usesNetworkProxy(controller.model, entry.server) ||
        controller.mode(entry.kind) == PreviewMode::Off ||
        (entry.confirmedLink && controller.mode(PreviewKind::Link) == PreviewMode::Off))
        return {};
    auto frame = entry.gif ? s.gif.still(byteBudget) : s.raster;
    if (!frame || frame->pixels.size() > byteBudget)
        return {};
    return LoadedPreviewPaint{s.background,
                              s.image,
                              s.caption->visible() ? s.caption : nullptr,
                              s.status->visible() ? s.status : nullptr,
                              std::move(frame),
                              entry.assetRevision,
                              s.web,
                              s.web ? s.background->style().radius.tl : 0};
}
void MediaPreviewCard::doLayout(Renderer &renderer) {
    auto &s = *impl_;
    s.gif.rebind(renderer);
    auto &controller = *s.controller.impl_;
    auto it = controller.entries.find(s.id);
    if (it == controller.entries.end())
        return;
    auto &entry = it->second;
    const float scale = s.scale;
    const bool replacing = s.controller.replacesUrl(s.id);
    const bool web = s.web = entry.confirmedLink;
    const float w = std::min(width(), 320 * scale);
    const float captionHeight =
        web || replacing
            ? controller.prepareCaption(renderer, *s.caption, *s.status, entry, w, scale)
            : 0;
    const float h = std::max(0.f, height() - 8 * scale - captionHeight);
    s.visibleAsset->asset = entry.asset;
    entry.lastUse = ++controller.clock;
    s.background->setSize(w, h + captionHeight);
    const auto fill = themeSurfaceColor("surface_container");
    s.background->setFill(fill);
    s.paintInk(fill);
    const float radius = Style::radiusLg * themeScale();
    s.background->setRadius(radius);
    s.image->setFit(web ? ImageFit::Cover : ImageFit::Contain);
    // Native Image rounds uniformly; the card surface shows through its two inner corners.
    s.image->setRadius(web ? radius : 0);
    if (entry.asset && entry.kind == PreviewKind::Image &&
        (s.shownRevision != entry.assetRevision ||
         (entry.gif && entry.error.empty() && !s.gif.matches(entry.gif)))) {
        if (!entry.gif) {
            s.gif.reset();
            s.image->clear(renderer);
            s.raster = entry.confirmedLink ? entry.thumbnail : readCardRaster(*entry.asset, scale);
        } else {
            s.raster.reset();
        }
        const bool loaded =
            entry.gif ? s.gif.load(*s.image, renderer, entry.gif)
                      : s.raster && s.image->setSourceRaw(renderer, s.raster->pixels.data(),
                                                          s.raster->pixels.size(), s.raster->width,
                                                          s.raster->height, 0, PixmapFormat::RGBA);
        if (!loaded) {
            entry.error = "Image decode failed.";
            if (entry.confirmedLink) {
                controller.decodeChanged = true;
                s.thumbnailAction->setSize(0, 0);
                setSize(width(), 0);
                setVisible(false);
                setHitTestVisible(false);
                s.shownRevision = entry.assetRevision;
                return;
            }
        }
        s.shownRevision = entry.assetRevision;
    }
    const bool thumb = entry.kind == PreviewKind::Image && entry.asset && entry.raster.width &&
                       entry.raster.height && entry.error.empty();
    s.image->setVisible(thumb);
    s.image->setPosition(0, 0);
    s.image->setSize(w, h);
    s.thumbnailAction->setPosition(0, 0);
    s.thumbnailAction->setSize(w, h + captionHeight);
    s.caption->setVisible(web || replacing);
    if (web) {
        s.typeIcon->setVisible(false);
        s.status->setPosition(8 * scale, h + 4 * scale);
        const float siteHeight = s.status->visible() ? s.status->height() + 2 * scale : 0;
        s.caption->setPosition(8 * scale, h + 4 * scale + siteHeight);
        Node::doLayout(renderer);
        return;
    }
    labelStyle(*s.status, Style::fontSizeCaption * scale, themeMessageFont(), 4);
    s.status->setMaxWidth(std::max(0.f, w - 16 * scale));
    s.status->setPosition(8 * scale, 8 * scale);
    const bool contentTile = !thumb && replacing;
    s.typeIcon->setVisible(contentTile);
    s.typeIcon->setName(entry.kind == PreviewKind::Audio   ? "music"
                        : entry.kind == PreviewKind::Video ? "video"
                                                           : "link");
    s.typeIcon->setPosition(8 * scale, 8 * scale);
    s.typeIcon->setSize(24 * scale, 24 * scale);
    if (contentTile)
        s.status->setPosition(8 * scale, 40 * scale);
    s.status->setVisible(!thumb);
    std::string downloadStatus = "Loading preview…";
    if (entry.pending && isMedia(entry.kind)) {
        if (!entry.progress)
            downloadStatus = "Queued for download…";
        else if (const auto &p = *entry.progress; p.total)
            downloadStatus = p.received >= p.total ? "Preparing preview…"
                                                   : "Downloading · " + downloadPercent(p);
        else
            downloadStatus = p.received
                                 ? "Downloading · " + transferByteCount(p.received) + " received"
                                 : "Downloading…";
    }
    s.status->setText(!entry.error.empty()     ? entry.error
                      : entry.pending          ? downloadStatus
                      : entry.downloadCanceled ? "Download canceled · Click to load"
                      : entry.asset ? (entry.kind == PreviewKind::Audio ? "Audio" : "Video")
                      : entry.fetched && entry.kind == PreviewKind::Link
                          ? (entry.imageUrl.empty() ? "No thumbnail available"
                             : controller.mode(PreviewKind::Image) == PreviewMode::Off
                                 ? "Web page · Thumbnail disabled"
                                 : "Web page · Load thumbnail")
                          : "Load preview");
    s.caption->setPosition(8 * scale, h + 4 * scale);
    Node::doLayout(renderer);
}
} // namespace blast
