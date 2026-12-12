#include "render/render_context.h"

#include "core/files/resource_paths.h"
#include "core/log.h"
#include "core/ui_phase.h"
#include "render/backend/render_backend.h"
#include "render/core/texture_handle.h"
#include "render/core/texture_manager.h"
#include "render/gl_shared_context.h"
#include "render/render_target.h"
#include "render/scene/custom_draw_node.h"
#include "render/scene/glyph_node.h"
#include "render/scene/image_node.h"
#include "render/scene/node.h"
#include "render/scene/rect_node.h"
#include "render/scene/spinner_node.h"
#include "render/scene/text_node.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <initializer_list>
#include <limits>
#include <string_view>
#include <utility>
#include <vector>

namespace {

  constexpr Logger kLog("render");
  constexpr float kSlowRenderOperationDebugMs = 50.0F;
  constexpr float kSlowRenderOperationWarnMs = 1000.0F;
  constexpr float kPaintCullSlack = 16.0F;

} // namespace

namespace {

  float elapsedSince(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
  }

  template <typename... Args> void logSlowRenderOperation(float ms, std::format_string<Args...> fmt, Args&&... args) {
    if (ms >= kSlowRenderOperationWarnMs) {
      kLog.warn(fmt, std::forward<Args>(args)...);
    } else if (ms >= kSlowRenderOperationDebugMs) {
      kLog.debug(fmt, std::forward<Args>(args)...);
    }
  }

  RenderScissor
  scissorForClip(float sw, float sh, float bw, float bh, float left, float top, float right, float bottom,
                bool partition = false) {
    const float scaleX = sw > 0.0F ? bw / sw : 1.0F;
    const float scaleY = sh > 0.0F ? bh / sh : 1.0F;
    const auto clampX = [bw](std::int32_t value) {
      return std::clamp(value, std::int32_t{0}, static_cast<std::int32_t>(std::ceil(bw)));
    };
    const auto clampY = [bh](std::int32_t value) {
      return std::clamp(value, std::int32_t{0}, static_cast<std::int32_t>(std::ceil(bh)));
    };
    const auto partitionEdge = [](float value, float extent) {
      const double maximum = std::min(
          static_cast<double>(extent), static_cast<double>(std::numeric_limits<std::int32_t>::max()));
      return static_cast<std::int32_t>(std::clamp(std::round(static_cast<double>(value)), 0.0, maximum));
    };

    // Round clip edges independently in buffer space. Rounding the size after
    // flooring the origin can drop the final column/row for fractional origins.
    const std::int32_t x0 = partition ? partitionEdge(left * scaleX, bw)
                                    : clampX(static_cast<std::int32_t>(std::floor(left * scaleX)));
    const std::int32_t x1 = partition ? partitionEdge(right * scaleX, bw)
                                    : clampX(static_cast<std::int32_t>(std::ceil(right * scaleX)));
    const std::int32_t y0 = partition ? partitionEdge((sh - bottom) * scaleY, bh)
                                    : clampY(static_cast<std::int32_t>(std::floor((sh - bottom) * scaleY)));
    const std::int32_t y1 = partition ? partitionEdge((sh - top) * scaleY, bh)
                                    : clampY(static_cast<std::int32_t>(std::ceil((sh - top) * scaleY)));
    return RenderScissor{
        .x = x0,
        .y = y0,
        .width = std::max(std::int32_t{0}, x1 - x0),
        .height = std::max(std::int32_t{0}, y1 - y0),
    };
  }

  RenderScissor intersectScissors(RenderScissor a, RenderScissor b) {
    const auto left = std::max(a.x, b.x), bottom = std::max(a.y, b.y);
    return {.x = left, .y = bottom,
            .width = std::max(0, std::min(a.x + a.width, b.x + b.width) - left),
            .height = std::max(0, std::min(a.y + a.height, b.y + b.height) - bottom)};
  }

  Mat3 nodeLocalTransform(const Node* node) {
    const float cx = node->transformOriginX();
    const float cy = node->transformOriginY();
    return Mat3::translation(node->x(), node->y())
        * Mat3::translation(cx, cy)
        * Mat3::rotation(node->rotation())
        * Mat3::scale(node->scaleX(), node->scaleY())
        * Mat3::translation(-cx, -cy);
  }
  // Proxy sources live outside the captured ownership tree. Record their
  // revisions when capturing instead of walking the whole subtree on cache hits.
  void collectProxySources(const Node* node, std::vector<std::pair<const Node*, std::uint64_t>>& sources) {
    if (node->type() == NodeType::RenderProxy) {
      const auto* source = static_cast<const RenderProxyNode*>(node)->source();
      if (source && std::ranges::none_of(sources, [source](const auto& entry) { return entry.first == source; })) {
        sources.emplace_back(source, source->paintRevision());
        collectProxySources(source, sources);
      }
    }
    for (const auto& child : node->children()) {
      collectProxySources(child.get(), sources);
    }
  }

} // namespace

struct RenderContext::PreparedClip {
  float left = 0.0F, top = 0.0F, right = 0.0F, bottom = 0.0F;
  bool hasClip = false;
  const RenderScissor* partition = nullptr;
  RenderScissor scissor{};
};

struct RenderContext::RenderPass {
  RenderTarget& target;
  float renderScale, sw, sh, bw, bh;
  ForegroundBlurCaches* blurCaches = nullptr;
  RenderFramebuffer* framebuffer = nullptr;
};

RenderContext::RenderContext() = default;

RenderContext::~RenderContext() { cleanup(); }

void RenderContext::initialize(GlSharedContext& shared) {
  cleanup();
  m_shared = &shared;
  m_backend = createDefaultRenderBackend();
  m_backend->initialize(shared);

  // Pango handles font fallback via Fontconfig automatically — no explicit chain.
  m_backend->textureManager().probeExtensions();
  m_textRenderer.initialize(m_backend.get(), &m_backend->textureManager());
  m_glyphRenderer.initialize(
      paths::libraryAssetPath("fonts/noctalia-tabler.ttf").string(), m_backend.get(), &m_backend->textureManager()
  );
  m_textRenderer.setFontFamily(m_textFontFamily);
  m_textRenderer.setBaseDirection(m_textBaseDirRtl);
  ++m_textMetricsGeneration;
  m_graphicsResetPending = false;
}

void RenderContext::restoreAfterGraphicsReset(GlSharedContext& shared) {
  if (m_backend == nullptr) {
    throw std::runtime_error("cannot restore an uninitialized render context");
  }
  m_shared = &shared;
  m_backend->initialize(shared);
  m_backend->textureManager().probeExtensions();
  invalidateGpuResourcesNextFrame();
}

void RenderContext::abandonForegroundBlurCaches(ForegroundBlurCaches& caches) noexcept {
  for (auto& [identity, cache] : caches) {
    if (cache.image)
      cache.image->abandon();
    if (cache.scratch)
      cache.scratch->abandon();
  }
}

void RenderContext::releaseForegroundBlurCaches(RenderTarget& target) {
  const auto entry = m_foregroundBlur.find(&target);
  if (!entry->second.empty() && !makeCurrentNoSurface()) {
    abandonForegroundBlurCaches(entry->second);
  }
  m_foregroundBlur.erase(entry);
  target.m_blurCacheOwner = nullptr;
}

void RenderContext::clearForegroundBlurCaches(bool abandon) {
  for (auto& [target, caches] : m_foregroundBlur) {
    target->m_blurCacheOwner = nullptr;
    if (abandon) {
      abandonForegroundBlurCaches(caches);
    }
  }
  m_foregroundBlur.clear();
}

void RenderContext::prepareForGraphicsReset() {
  if (m_backend == nullptr) {
    return;
  }

  clearForegroundBlurCaches(true);
  m_textRenderer.abandonGlyphTextures();
  m_glyphRenderer.abandonGlyphTextures();
  m_backend->abandonAfterGraphicsReset();
}

bool RenderContext::makeCurrentNoSurface() {
  if (m_backend == nullptr || m_graphicsResetPending) {
    return false;
  }
  return m_backend->makeCurrentNoSurface();
}

bool RenderContext::makeCurrent(RenderTarget& target) {
  return m_backend != nullptr && !m_graphicsResetPending && m_backend->makeCurrent(target);
}

void RenderContext::setTextFontFamily(std::string family) {
  if (family.empty()) {
    family = "sans-serif";
  }
  if (m_textFontFamily == family) {
    return;
  }
  makeCurrentNoSurface();
  m_textFontFamily = std::move(family);
  m_textRenderer.setFontFamily(m_textFontFamily);
  ++m_textMetricsGeneration;
}

void RenderContext::setTextBaseDirection(bool rtl) {
  if (m_textBaseDirRtl == rtl) {
    return;
  }
  makeCurrentNoSurface();
  m_textBaseDirRtl = rtl;
  m_textRenderer.setBaseDirection(rtl);
  ++m_textMetricsGeneration;
}

void RenderContext::notifyFontConfigChanged() {
  m_textRenderer.notifyFontConfigChanged();
  ++m_textMetricsGeneration;
}

void RenderContext::renderScene(RenderTarget& target, Node* sceneRoot, Node* overlay) {
  if (m_backend == nullptr || m_graphicsResetPending) {
    return;
  }
  const auto totalStart = std::chrono::steady_clock::now();
  if (target.m_blurCacheOwner != nullptr && target.m_blurCacheOwner != this) {
    target.m_blurCacheOwner->releaseForegroundBlurCaches(target);
  }
  if (!m_backend->beginFrame(target)) {
    return;
  }

  for (Node* root : {sceneRoot, overlay}) {
    if (root != nullptr && m_gpuResourceGeneration != 0 && root->gpuResourceGeneration() != m_gpuResourceGeneration) {
      root->invalidateGpuResources(target.renderer(), m_gpuResourceGeneration);
    }
  }

  if (m_glyphTexturesDirty) {
    clearForegroundBlurCaches();
    m_textRenderer.invalidateGlyphTextures();
    m_glyphRenderer.invalidateGlyphTextures();
    m_glyphTexturesDirty = false;
  }

  RenderPass pass{
      target,
      target.contentScale(),
      static_cast<float>(target.logicalWidth()),
      static_cast<float>(target.logicalHeight()),
      static_cast<float>(target.bufferWidth()),
      static_cast<float>(target.bufferHeight())
  };
  if (const auto entry = m_foregroundBlur.find(&target); entry != m_foregroundBlur.end()) {
    pass.blurCaches = &entry->second;
    for (auto& [identity, cache] : *pass.blurCaches) {
      cache.used = false;
    }
  }

  const auto drawStart = std::chrono::steady_clock::now();
  {
    UiPhaseScope renderPhase(UiPhase::Render);
    for (const Node* root : {sceneRoot, overlay}) {
      if (root != nullptr) {
        renderNode(pass, root, Mat3::identity(), 1.0F, {}, false, false);
      }
    }
  }
  if (pass.blurCaches != nullptr) {
    std::erase_if(*pass.blurCaches, [](const auto& entry) { return !entry.second.used; });
    if (pass.blurCaches->empty()) {
      releaseForegroundBlurCaches(target);
    }
  }
  float ms = elapsedSince(drawStart);
  logSlowRenderOperation(
      ms, "scene draw took {:.1F}ms ({}x{} logical, {}x{} buffer)", ms, target.logicalWidth(), target.logicalHeight(),
      target.bufferWidth(), target.bufferHeight()
  );

  m_backend->endFrame(target);
  const RenderGraphicsResetStatus resetStatus = m_backend->graphicsResetStatus();
  ms = elapsedSince(totalStart);
  logSlowRenderOperation(ms, "renderScene took {:.1F}ms total", ms);
  if (resetStatus != RenderGraphicsResetStatus::NoError) {
    handleGraphicsReset(resetStatus);
  }
}

TextMetrics RenderContext::measureTextScaled(
    float scale, std::string_view text, float fontSize, const TextFont& font, float maxWidth, int maxLines,
    TextAlign align, TextEllipsize ellipsize, bool useMarkup
) {
  auto m = m_textRenderer.measure(scale, text, fontSize, font, maxWidth, maxLines, align, ellipsize, useMarkup);
  return TextMetrics{
      .width = m.width,
      .left = m.left,
      .right = m.right,
      .top = m.top,
      .bottom = m.bottom,
      .inkTop = m.inkTop,
      .inkBottom = m.inkBottom,
      .inkLeft = m.inkLeft,
      .inkRight = m.inkRight,
      .lineCount = m.lineCount,
      .alignOffsetX = m.alignOffsetX,
      .layoutBaseline = m.layoutBaseline,
      .layoutHeight = m.layoutHeight
  };
}

TextMetrics RenderContext::measureFontScaled(float scale, float fontSize, const TextFont& font) {
  auto m = m_textRenderer.measureFont(scale, fontSize, font);
  return TextMetrics{
      .width = m.width,
      .left = m.left,
      .right = m.right,
      .top = m.top,
      .bottom = m.bottom,
      .inkTop = m.inkTop,
      .inkBottom = m.inkBottom,
      .inkLeft = m.inkLeft,
      .inkRight = m.inkRight,
      .capHeight = m.capHeight
  };
}

void RenderContext::measureTextCursorStopsScaled(
    float scale, std::string_view text, float fontSize, const std::vector<std::size_t>& byteOffsets,
    std::vector<float>& outStops, const TextFont& font
) {
  m_textRenderer.measureCursorStops(scale, text, fontSize, byteOffsets, outStops, font);
}

void RenderContext::measureTextCursorStopsWrappedScaled(
    float scale, std::string_view text, float fontSize, const std::vector<std::size_t>& byteOffsets, float maxWidth,
    std::vector<TextCursorStop>& outStops, const TextFont& font, bool includeCells, bool useMarkup
) {
  m_textRenderer.measureCursorStopsWrapped(
      scale, text, fontSize, byteOffsets, maxWidth, outStops, font, includeCells, useMarkup
  );
}

void RenderContext::measureTextCharSpansScaled(
    float scale, std::string_view text, float fontSize, const std::vector<std::size_t>& byteOffsets,
    std::vector<TextCharSpan>& outSpans, const TextFont& font
) {
  m_textRenderer.measureCharSpans(scale, text, fontSize, byteOffsets, outSpans, font);
}

TextMetrics RenderContext::measureGlyphScaled(float scale, char32_t codepoint, float fontSize) {
  auto m = m_glyphRenderer.measureGlyph(scale, codepoint, fontSize);
  return TextMetrics{
      .width = m.width,
      .left = m.left,
      .right = m.right,
      .top = m.top,
      .bottom = m.bottom,
      .inkTop = m.top,
      .inkBottom = m.bottom,
      .inkLeft = m.left,
      .inkRight = m.right
  };
}

TextureManager& RenderContext::textureManager() {
  makeCurrentNoSurface();
  return m_backend->textureManager();
}

void RenderContext::invalidateGpuResourcesNextFrame() noexcept {
  ++m_gpuResourceGeneration;
  m_glyphTexturesDirty = true;
}

void RenderContext::handleGraphicsReset(RenderGraphicsResetStatus status) {
  if (m_graphicsResetPending) {
    return;
  }
  m_graphicsResetPending = true;
  m_shared->reportGraphicsReset(status, "render");
}

void RenderContext::renderNode(
    RenderPass& pass, const Node* node, const Mat3& parentTransform, float parentOpacity, const PreparedClip& clip,
    bool ignoreNodeOpacity, bool parentPaintContained, bool localBlurSource
) {
  if (!node->visible()) {
    return;
  }

  const auto renderScale = pass.renderScale;
  const auto sw = pass.sw, sh = pass.sh, bw = pass.bw, bh = pass.bh;
  const Mat3 worldTransform = localBlurSource ? Mat3::identity() : parentTransform * nodeLocalTransform(node);
  const float effectiveOpacity = ignoreNodeOpacity ? parentOpacity : parentOpacity * node->opacity();
  const bool paintContained = parentPaintContained || node->paintContained();
  const bool canCull = paintContained
      && clip.hasClip
      && node->type() != NodeType::RenderProxy
      && node->width() > 0.0F
      && node->height() > 0.0F;
  float boundsLeft = 0.0F;
  float boundsTop = 0.0F;
  float boundsRight = 0.0F;
  float boundsBottom = 0.0F;
  if (canCull || node->clipChildren()) {
    Node::transformedBounds(node, worldTransform, boundsLeft, boundsTop, boundsRight, boundsBottom);
  }

  if (canCull
      && (boundsRight + kPaintCullSlack <= clip.left
          || boundsLeft - kPaintCullSlack >= clip.right
          || boundsBottom + kPaintCullSlack <= clip.top
          || boundsTop - kPaintCullSlack >= clip.bottom)) {
    return;
  }

  const auto applyClip = [&] {
    if (clip.hasClip) {
      m_backend->setScissor(clip.scissor);
    } else {
      m_backend->disableScissor();
    }
  };
  applyClip();
  if (node->foregroundBlurRadius() > 0.0F && !localBlurSource) {
    // Capture locally, without inherited opacity or clipping; composite once in
    // the original scene. Never continue into the sharp-source traversal.
    const float width = node->width(), height = node->height();
    const float pixelsWide = std::ceil(width * renderScale);
    const float pixelsHigh = std::ceil(height * renderScale);
    const int limit = m_backend->maxTextureSize();
    if (!std::isfinite(pixelsWide) || !std::isfinite(pixelsHigh)
        || pixelsWide <= 0.0F || pixelsHigh <= 0.0F
        || limit <= 0 || pixelsWide > static_cast<float>(limit) || pixelsHigh > static_cast<float>(limit)) {
      ++m_foregroundBlurFailures;
      return;
    }
    if (pass.blurCaches == nullptr) {
      pass.blurCaches = &m_foregroundBlur.try_emplace(&pass.target).first->second;
      pass.target.m_blurCacheOwner = this;
    }
    auto& cache = (*pass.blurCaches)[node->renderIdentity()];
    cache.used = true;
    const auto w = static_cast<std::uint32_t>(pixelsWide);
    const auto h = static_cast<std::uint32_t>(pixelsHigh);
    const auto restoreSceneState = [&] {
      if (pass.framebuffer != nullptr) {
        m_backend->bindFramebuffer(*pass.framebuffer);
      } else {
        m_backend->bindDefaultFramebuffer();
      }
      m_backend->setViewport(static_cast<std::uint32_t>(bw), static_cast<std::uint32_t>(bh));
      m_backend->setBlendMode(RenderBlendMode::PremultipliedAlpha);
      applyClip();
    };
    try {
      if (!cache.image || !cache.scratch || cache.image->width() != w || cache.image->height() != h) {
        cache.image = m_backend->createFramebuffer(w, h);
        cache.scratch = m_backend->createFramebuffer(w, h);
        cache.revision = 0;
        restoreSceneState();
      }
      if (!cache.image || !cache.scratch || !cache.image->valid() || !cache.scratch->valid()) {
        ++m_foregroundBlurFailures;
        return;
      }
      const bool sourceChanged = cache.revision == node->paintRevision()
          && std::ranges::any_of(cache.proxySources, [](const auto& entry) {
               return entry.first->paintRevision() != entry.second;
             });
      if (cache.revision != node->paintRevision() || sourceChanged || cache.scale != renderScale
          || cache.width != width || cache.height != height) {
        cache.proxySources.clear();
        collectProxySources(node, cache.proxySources);
        const auto failuresBeforeCapture = m_foregroundBlurFailures;
        m_backend->bindFramebuffer(*cache.image);
        m_backend->setViewport(w, h);
        m_backend->disableScissor();
        m_backend->clear(rgba(0.0F, 0.0F, 0.0F, 0.0F));
        m_backend->setBlendMode(RenderBlendMode::PremultipliedAlpha);
        RenderPass capture{pass.target, renderScale, width,           height,
                           pixelsWide,  pixelsHigh,  pass.blurCaches, cache.image.get()};
        const PreparedClip captureClip{
            0.0F,
            0.0F,
            width,
            height,
            true,
            nullptr,
            RenderScissor{0, 0, static_cast<std::int32_t>(w), static_cast<std::int32_t>(h)}
        };
        renderNode(capture, node, Mat3::identity(), 1.0F, captureClip, true, false, true);
        m_backend->disableScissor();
        m_backend->setBlendMode(RenderBlendMode::Disabled);
        // The native Gaussian shader supports up to forty physical taps.
        const float radius = std::clamp(node->foregroundBlurRadius() * renderScale, 1.0F, 40.0F);
        m_backend->bindFramebuffer(*cache.scratch);
        m_backend->drawFramebufferBlur(cache.image->colorTexture(), w, h, 1.0F, 0.0F, radius);
        m_backend->bindFramebuffer(*cache.image);
        m_backend->drawFramebufferBlur(cache.scratch->colorTexture(), w, h, 0.0F, 1.0F, radius);
        restoreSceneState();
        // A failed nested capture must be retried, not frozen into this cache.
        cache.revision = failuresBeforeCapture == m_foregroundBlurFailures ? node->paintRevision() : 0;
        cache.scale = renderScale;
        cache.width = width;
        cache.height = height;
      }
      // Glyph RGBA composition accepts premultiplied textures; image composition
      // would multiply alpha a second time. Framebuffer textures are bottom-up.
      const Color tint = node->type() == NodeType::RenderProxy
          ? static_cast<const RenderProxyNode*>(node)->blurTint() : Color{.a = 0.0F};
      m_backend->drawGlyph(RenderGlyphDraw{
          .texture = cache.image->colorTexture(),
          .surfaceWidth = sw, .surfaceHeight = sh,
          .width = width, .height = height,
          .v0 = 1.0F, .v1 = 0.0F,
          .opacity = effectiveOpacity,
          .tint = tint,
          .tinted = tint.a > 0.0F,
          .transform = worldTransform,
      });
    } catch (const std::exception& error) {
      // Privacy-sensitive effect: a failed capture must never reveal its source.
      cache.revision = 0;
      ++m_foregroundBlurFailures;
      restoreSceneState();
      kLog.warn("foreground blur capture failed: {}", error.what());
    } catch (...) {
      cache.revision = 0;
      restoreSceneState();
      throw;
    }
    return;
  }

  switch (node->type()) {
  case NodeType::Rect: {
    const auto& style = static_cast<const RectNode*>(node)->style();
    if (effectiveOpacity == 0.0F
        || (style.fillMode != FillMode::LinearGradient
            && style.fill.a == 0.0F
            && (style.borderWidth <= 0.0F || style.border.a == 0.0F))) {
      break;
    }
    if (effectiveOpacity == 1.0F) {
      m_backend->drawRect(sw, sh, node->width(), node->height(), style, worldTransform);
      break;
    }
    auto faded = style;
    faded.fill.a *= effectiveOpacity;
    faded.border.a *= effectiveOpacity;
    if (faded.fillMode == FillMode::LinearGradient) {
      for (auto& stop : faded.gradientStops) {
        stop.color.a *= effectiveOpacity;
      }
    }
    m_backend->drawRect(sw, sh, node->width(), node->height(), faded, worldTransform);
    break;
  }
  case NodeType::Text: {
    const auto* text = static_cast<const TextNode*>(node);
    if (!text->text().empty()) {
      const TextFont& font = text->font();
      if (text->hasShadow()) {
        auto shadowColor = text->shadowColor();
        shadowColor.a *= effectiveOpacity;
        const Mat3 shadowTransform = worldTransform * Mat3::translation(text->shadowOffsetX(), text->shadowOffsetY());
        m_textRenderer.draw(
            renderScale, sw, sh, 0.0F, 0.0F, text->text(), text->fontSize(), shadowColor, shadowTransform, font,
            text->maxWidth(), text->maxLines(), text->textAlign(), text->ellipsize(), text->useMarkup(), true,
            text->inkCenterY()
        );
      }
      auto color = text->color();
      color.a *= effectiveOpacity;
      m_textRenderer.draw(
          renderScale, sw, sh, 0.0F, 0.0F, text->text(), text->fontSize(), color, worldTransform, font,
          text->maxWidth(), text->maxLines(), text->textAlign(), text->ellipsize(), text->useMarkup(), false,
          text->inkCenterY(), text->paintExclusion() ? &*text->paintExclusion() : nullptr
      );
    }
    break;
  }
  case NodeType::Image: {
    const auto* img = static_cast<const ImageNode*>(node);
    if (img->textureId() != 0) {
      m_backend->drawImage(
          RenderImageDraw{
              .texture = img->textureId(),
              .surfaceWidth = sw,
              .surfaceHeight = sh,
              .width = node->width(),
              .height = node->height(),
              .tint = img->tint(),
              .saturation = img->saturation(),
              .monochromeTint = img->monochromeTint(),
              .alphaMaskTint = img->alphaMaskTint(),
              .opacity = effectiveOpacity,
              .radius = img->radius(),
              .borderColor = img->borderColor(),
              .borderWidth = img->borderWidth(),
              .fitMode = static_cast<RenderImageFitMode>(img->fitMode()),
              .textureWidth = static_cast<float>(img->textureWidth()),
              .textureHeight = static_cast<float>(img->textureHeight()),
              .transform = worldTransform,
              .scrim = img->scrim(),
          }
      );
    }
    break;
  }
  case NodeType::Glyph: {
    const auto* icon = static_cast<const GlyphNode*>(node);
    if (icon->codepoint() != 0) {
      if (icon->hasShadow()) {
        auto shadowColor = icon->shadowColor();
        shadowColor.a *= effectiveOpacity;
        const Mat3 shadowTransform = worldTransform * Mat3::translation(icon->shadowOffsetX(), icon->shadowOffsetY());
        m_glyphRenderer.drawGlyph(
            renderScale, sw, sh, 0.0F, 0.0F, icon->codepoint(), icon->fontSize(), shadowColor, shadowTransform
        );
      }
      auto color = icon->color();
      color.a *= effectiveOpacity;
      m_glyphRenderer.drawGlyph(
          renderScale, sw, sh, 0.0F, 0.0F, icon->codepoint(), icon->fontSize(), color, worldTransform
      );
    }
    break;
  }
  case NodeType::Spinner: {
    const auto* spinner = static_cast<const SpinnerNode*>(node);
    auto style = spinner->style();
    style.color.a *= effectiveOpacity;
    m_backend->drawSpinner(sw, sh, node->width(), node->height(), style, worldTransform);
    break;
  }
  case NodeType::RenderProxy: {
    const auto* proxy = static_cast<const RenderProxyNode*>(node);
    const Node* source = proxy->source();
    bool sourceContainsProxy = false;
    for (const Node* current = node; current != nullptr; current = current->parent()) {
      if (current == source) {
        sourceContainsProxy = true;
        break;
      }
    }
    if (source != nullptr && !sourceContainsProxy) {
      const Mat3 sourceParent = worldTransform * Mat3::translation(-source->x(), -source->y());
      renderNode(pass, source, sourceParent, effectiveOpacity, clip, true, false);
    }
    return;
  }
  case NodeType::CustomDraw:
    static_cast<const CustomDrawNode*>(node)->draw(
        *m_backend,
        CustomDrawContext{
            .surfaceWidth = sw,
            .surfaceHeight = sh,
            .pixelScaleX = sw > 0.0F ? bw / sw : 1.0F,
            .pixelScaleY = sh > 0.0F ? bh / sh : 1.0F,
            .transform = worldTransform,
            .opacity = effectiveOpacity,
            .width = node->width(),
            .height = node->height(),
        }
    );
    break;
  case NodeType::Base:
    break;
  }

  const auto& children = node->children();
  if (children.empty()) {
    return;
  }

  const auto drawChildren = [&](const PreparedClip& childClip) {
    // Fast path: children are already in zIndex order (the common case — most
    // callers never touch zIndex, or set it identically across siblings).
    bool childrenSorted = true;
    for (std::size_t i = 1; i < children.size(); ++i) {
      if (children[i]->zIndex() < children[i - 1]->zIndex()) {
        childrenSorted = false;
        break;
      }
    }
    if (childrenSorted) {
      for (const auto& child : children) {
        renderNode(pass, child.get(), worldTransform, effectiveOpacity, childClip, false, paintContained);
      }
    } else {
      std::vector<const Node*> orderedChildren;
      orderedChildren.reserve(children.size());
      for (const auto& child : children) {
        orderedChildren.push_back(child.get());
      }
      std::ranges::stable_sort(orderedChildren, [](const Node* a, const Node* b) { return a->zIndex() < b->zIndex(); });
      for (const auto* child : orderedChildren) {
        renderNode(pass, child, worldTransform, effectiveOpacity, childClip, false, paintContained);
      }
    }
  };

  if (!node->clipChildren()) {
    drawChildren(clip);
    return;
  }

  PreparedClip childClip{
      .left = clip.hasClip ? std::max(clip.left, boundsLeft) : boundsLeft,
      .top = clip.hasClip ? std::max(clip.top, boundsTop) : boundsTop,
      .right = clip.hasClip ? std::min(clip.right, boundsRight) : boundsRight,
      .bottom = clip.hasClip ? std::min(clip.bottom, boundsBottom) : boundsBottom,
      .hasClip = true,
      .partition = clip.partition,
  };
  if (childClip.right <= childClip.left || childClip.bottom <= childClip.top) {
    return;
  }

  RenderScissor childPartition{};
  if (const auto* edges = node->pixelPartitionClip()) {
    const Vec2 a = worldTransform.transformPoint(edges->left, edges->top);
    const Vec2 b = worldTransform.transformPoint(edges->right, edges->bottom);
    if (!std::isfinite(a.x) || !std::isfinite(a.y) || !std::isfinite(b.x) || !std::isfinite(b.y)) {
      return;
    }
    childPartition = scissorForClip(
        sw, sh, bw, bh, std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y), true
    );
    if (clip.hasClip) {
      childPartition = intersectScissors(childPartition, clip.scissor);
    }
    childClip.partition = &childPartition;
  }

  if (clip.hasClip
      && childClip.left == clip.left
      && childClip.top == clip.top
      && childClip.right == clip.right
      && childClip.bottom == clip.bottom) {
    childClip.scissor = childClip.partition == clip.partition ? clip.scissor : childPartition;
  } else {
    childClip.scissor =
        scissorForClip(sw, sh, bw, bh, childClip.left, childClip.top, childClip.right, childClip.bottom);
    if (childClip.partition != nullptr) {
      childClip.scissor = intersectScissors(childClip.scissor, *childClip.partition);
    }
  }
  if (childClip.partition != nullptr && (childClip.scissor.width <= 0 || childClip.scissor.height <= 0)) {
    return;
  }
  drawChildren(childClip);
}

void RenderContext::cleanup() {
  // Need a current context to destroy GL resources, but we may not have a surface.
  const bool current = m_backend != nullptr && m_backend->makeCurrentNoSurface();
  clearForegroundBlurCaches(!current || m_graphicsResetPending);

  // Text renderers first — they destroy GL textures and need a current context.
  m_textRenderer.cleanup();
  m_glyphRenderer.cleanup();

  if (m_backend != nullptr) {
    m_backend->cleanup();
    m_backend.reset();
  }
}
