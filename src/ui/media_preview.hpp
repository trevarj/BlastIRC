#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <render/core/color.h>
#include <render/scene/input_area.h>
#include <span>
#include <string>
#include <string_view>
#include <tuple>

class InputDispatcher;
class Box;
class Image;
class Label;
struct DecodedRasterImage;
namespace blast {
struct Model;
enum class PreviewMode;
using MediaPreviewPolicy = std::tuple<PreviewMode, PreviewMode, PreviewMode, int, int, int, bool>;
MediaPreviewPolicy mediaPreviewPolicy(const Model &);
struct LoadedPreviewPaint {
    const Box *backing;
    const Image *image;
    const Label *caption, *site;
    std::shared_ptr<const DecodedRasterImage> still;
    std::uint64_t revision;
    bool cover;
    float radius;
};
class MediaPreviewCard;
// UI-thread controller. Destroy before the overlay host; invalidate before buffer/policy
// retirement.
class MediaPreviewController {
  public:
    MediaPreviewController(Model &, Node &overlayHost, std::string caBundle = {});
    ~MediaPreviewController();
    MediaPreviewController(const MediaPreviewController &) = delete;
    MediaPreviewController &operator=(const MediaPreviewController &) = delete;
    void setInputDispatcher(InputDispatcher &);
    void setChanged(std::function<void()>);
    void setAudioDock(Node *pane);
    float layoutAudioDock(Node &pane, float x, float y, float width, float maxHeight, float scale);
    void setWindowActive(bool active);
    void update(float width, float height, float scale,
                const std::function<bool()> &makeCurrent = {});
    bool openUrl(std::string_view, std::uint64_t messageId = 0, const std::string &server = {});
    bool handleKey(const InputArea::KeyData &);
    bool active() const;
    bool modalActive() const;
    bool ready(std::uint64_t messageId = 0) const;
    bool pending(std::uint64_t messageId) const;
    std::string_view error(std::uint64_t messageId = 0) const;
    bool replacesUrl(std::uint64_t messageId) const;
    bool canLoadPreview(std::uint64_t messageId, std::string_view originalUrl) const;
    bool loadPreview(std::uint64_t messageId, std::string_view originalUrl);
    void close();
    void invalidate();
    void retainMessages(std::span<const std::uint64_t>);
    // No network for unreadable rows. One first URL per stable message identity.
    void bind(std::uint64_t messageId, std::string_view firstUrl, bool readable,
              bool automaticAllowed = true, const std::string &server = {});
    float measure(Renderer &, std::uint64_t messageId, float actualWidth, float scale) const;

  private:
    friend class MediaPreviewCard;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
class MediaPreviewCard final : public Node {
  public:
    explicit MediaPreviewCard(MediaPreviewController &);
    ~MediaPreviewCard() override;
    void setOpenLink(std::function<void(std::string, std::uint64_t)>);
    void setReadable(std::function<bool(std::uint64_t)>);
    void setBackdrop(Color);
    void bind(std::uint64_t messageId, std::string_view firstUrl, bool readable,
              bool automaticAllowed = true, const std::string &server = {});
    float measure(Renderer &, float actualWidth, float scale) const;
    void sync(Renderer &, float width, float scale);
    std::optional<LoadedPreviewPaint> loadedPaint(std::size_t pixelBudget) const;

  protected:
    void doLayout(Renderer &) override;
    void doRebindRenderer(Renderer &) override;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace blast
