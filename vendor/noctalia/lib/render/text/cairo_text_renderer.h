#pragma once

#include "render/core/renderer.h"
#include "render/core/texture_handle.h"

#include <cstddef>
#include <cstdint>
#include <list>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// Forward declarations to avoid dragging Pango headers into every TU.
using PangoContext = struct _PangoContext;
using PangoFontDescription = struct _PangoFontDescription;
using PangoFontMap = struct _PangoFontMap;
using PangoLayout = struct _PangoLayout;

class RenderBackend;
class TextureManager;
struct Color;
struct Mat3;
struct LayoutRect;

// Pango/Cairo-backed text renderer.
//
// Rasterizes a shaped PangoLayout into an ARGB32 Cairo surface, uploads it as
// a premultiplied RGBA texture, and submits glyph quads to RenderBackend.
// Handles Latin, CJK, Arabic, BiDi, and COLR v1 emoji via fontconfig fallback.
//
// measure() and truncate() do not require a current render context.
// draw() needs the render backend context current (creates/binds textures).
class CairoTextRenderer {
public:
  struct TextMetrics {
    float width = 0.0F;
    float left = 0.0F;
    float right = 0.0F;
    float top = 0.0F;       // negative — above baseline
    float bottom = 0.0F;    // positive — below baseline
    float inkTop = 0.0F;    // negative — visible ink above baseline
    float inkBottom = 0.0F; // positive — visible ink below baseline
    float inkLeft = 0.0F;   // visible ink left edge relative to layout origin
    float inkRight = 0.0F;  // visible ink right edge relative to layout origin
    float capHeight = 0.0F; // measured baseline-to-cap-top of 'H' (0 if unavailable)
    int lineCount = 0;      // laid-out line count (0 for empty text)
    // Left edge of the leftmost line within maxWidth; rasterizeLayout crops it.
    float alignOffsetX = 0.0F;
    // Exact Pango geometry in logical px, independent of ink/clipping extents.
    float layoutBaseline = 0.0F; // first baseline from layout origin
    float layoutHeight = 0.0F;   // logical layout height
  };

  CairoTextRenderer();
  ~CairoTextRenderer();

  CairoTextRenderer(const CairoTextRenderer&) = delete;
  CairoTextRenderer& operator=(const CairoTextRenderer&) = delete;

  void initialize(RenderBackend* backend, TextureManager* textures);
  void cleanup();

  void setFontFamily(std::string family);
  void setBaseDirection(bool rtl);
  void notifyFontConfigChanged();

  // Drops the uploaded glyph textures (keeping CPU-side metrics) so they are
  // re-rasterized on the next draw. Used to recover from GPU memory loss across
  // suspend/resume on drivers that do not preserve VRAM. Requires the render
  // context to be current.
  void invalidateGlyphTextures();
  void abandonGlyphTextures() noexcept;

  TextMetrics measure(
      float contentScale, std::string_view text, float fontSize, const TextFont& font = {}, float maxWidth = 0.0F,
      int maxLines = 0, TextAlign align = TextAlign::Start, TextEllipsize ellipsize = TextEllipsize::End,
      bool useMarkup = false
  );
  // Metrics of `font` (an empty family = the active family set by setFontFamily()).
  TextMetrics measureFont(float contentScale, float fontSize, const TextFont& font = {}) const;
  void measureCursorStops(
      float contentScale, std::string_view text, float fontSize, const std::vector<std::size_t>& byteOffsets,
      std::vector<float>& outStops, const TextFont& font = {}
  );
  // byteOffsets index decoded layout text when useMarkup is true.
  void measureCursorStopsWrapped(
      float contentScale, std::string_view text, float fontSize, const std::vector<std::size_t>& byteOffsets,
      float maxWidth, std::vector<TextCursorStop>& outStops, const TextFont& font = {}, bool includeCells = false,
      bool useMarkup = false
  );
  void measureCharSpans(
      float contentScale, std::string_view text, float fontSize, const std::vector<std::size_t>& byteOffsets,
      std::vector<TextCharSpan>& outSpans, const TextFont& font = {}
  );

  // coverageOnly draws a uniformly tinted glyph mask, excluding markup backgrounds.
  // inkCenterY optionally aligns visible raster ink to a local baseline-relative target.
  void draw(
      float contentScale, float surfaceWidth, float surfaceHeight, float x, float baselineY, std::string_view text,
      float fontSize, const Color& color, const Mat3& transform, const TextFont& font = {}, float maxWidth = 0.0F,
      int maxLines = 0, TextAlign align = TextAlign::Start, TextEllipsize ellipsize = TextEllipsize::End,
      bool useMarkup = false, bool coverageOnly = false, std::optional<float> inkCenterY = std::nullopt,
      const LayoutRect* paintExclusion = nullptr
  );

private:
  struct CursorLineBounds {
    float y;
    float height;
  };
  // Reused per-layout scratch; no line-bound allocation on each cursor query.
  std::vector<CursorLineBounds> m_cursorLineBounds;

  struct FontSizeKey {
    std::uint32_t sizeBits;
    std::uint32_t scaleBits;
    bool operator==(const FontSizeKey&) const = default;
  };

  struct MetricsParams {
    FontSizeKey fontSize;
    std::uint32_t maxWidthBits;
    std::uint16_t maxLines;
    TextAlign align;
    TextEllipsize ellipsize;
    bool useMarkup;
    bool operator==(const MetricsParams&) const = default;
  };

  struct RasterParams {
    MetricsParams layout;
    std::uint32_t colorRgba = 0;
    bool coverageOnly;
    bool operator==(const RasterParams&) const = default;
  };

  template <typename Params> struct TextKeyView {
    std::string_view text;
    const TextFont& font;
    const Params& params;

    bool operator==(const TextKeyView& other) const noexcept {
      return params == other.params && text == other.text && font == other.font;
    }
  };

  template <typename Params> struct TextKey {
    std::string text;
    TextFont font;
    Params params;

    explicit TextKey(TextKeyView<Params> view) : text(view.text), font(view.font), params(view.params) {}
    operator TextKeyView<Params>() const noexcept { return {text, font, params}; }
  };

  using CacheKey = TextKey<RasterParams>;
  using CacheKeyView = TextKeyView<RasterParams>;
  using MetricsKey = TextKey<MetricsParams>;
  using MetricsKeyView = TextKeyView<MetricsParams>;
  using FontMetricsKey = std::pair<TextFont, FontSizeKey>;
  using FontMetricsKeyView = std::pair<const TextFont&, const FontSizeKey&>;

  struct KeyHash {
    using is_transparent = void;
    std::size_t operator()(const CacheKeyView& key) const noexcept;
    std::size_t operator()(const MetricsKeyView& key) const noexcept;
    std::size_t operator()(const FontMetricsKeyView& key) const noexcept;
  };

  template <typename View> struct KeyEqual {
    using is_transparent = void;
    bool operator()(const View& left, const View& right) const noexcept { return left == right; }
  };

  static MetricsParams metricsParams(
      float contentScale, float fontSize, float maxWidth, int maxLines, TextAlign align, TextEllipsize ellipsize,
      bool useMarkup
  );

  // LruList is a list of pointers into map keys — we break the otherwise
  // circular type dependency (CacheEntry ↔ CacheMap) this way. CacheKey* is
  // stable because unordered_map never moves key-value nodes under insert
  // (we also reserve bucket capacity upfront to avoid rehashing).
  using LruList = std::list<const CacheKey*>;

  // A very tall text block can exceed the backend texture limit (typically
  // 4096 or 8192). We slice the Pango layout into N vertically-stacked tiles,
  // each its own texture sized within that limit. draw() emits one quad per tile;
  // tiles abut on exact buffer-pixel boundaries so there is no visible seam.
  struct Tile {
    TextureHandle texture;
    int pixelHeight = 0;  // raster pixels
    int pixelYOffset = 0; // from top of full layout, in raster pixels
  };

  struct CacheEntry {
    std::vector<Tile> tiles;
    int pixelWidth = 0;   // total raster surface pixel width
    int pixelHeight = 0;  // total raster surface pixel height (sum of tiles)
    float baselinePx = 0; // baseline from top of full layout, in raster pixels
    float inkOffsetX = 0; // raster px from surface left to logical text origin
    std::optional<float> glyphInkCenterY; // logical pixels relative to the raster baseline
    bool glyphInkKnown = false;
    TextMetrics metrics;  // logical metrics in logical (unscaled) pixels
    std::size_t bytes = 0;
    bool tinted = false; // true: alpha coverage, tint in shader; false: premul RGBA
    LruList::iterator lruIt;
  };

  using CacheMap = std::unordered_map<CacheKey, CacheEntry, KeyHash, KeyEqual<CacheKeyView>>;
  using MetricsMap = std::unordered_map<MetricsKey, TextMetrics, KeyHash, KeyEqual<MetricsKeyView>>;
  using FontMetricsMap = std::unordered_map<FontMetricsKey, TextMetrics, KeyHash, KeyEqual<FontMetricsKeyView>>;

  // Font description for `font` at a raster pixel size; an empty family resolves to
  // the active family. Caller owns it (pango_font_description_free).
  PangoFontDescription* newFontDescription(const TextFont& font, float rasterSize) const;
  // Build a PangoLayout at the given scaled size. Caller owns the layout (g_object_unref).
  PangoLayout* buildLayout(
      float contentScale, std::string_view text, float fontSize, const TextFont& font, float maxWidthPxScaled,
      int maxLines, TextAlign align, TextEllipsize ellipsize = TextEllipsize::End, bool useMarkup = false
  ) const;
  // Render a layout into a new GL texture; fills out fields of `entry`.
  // When `tinted` is true, rasterizes as CAIRO_FORMAT_A8 and uploads alpha
  // coverage so the color is applied via u_tint at draw time. When false,
  // rasterizes as CAIRO_FORMAT_ARGB32 with `color` baked in for default-colored
  // runs alongside COLR emoji or explicit markup foreground/background colors.
  void rasterizeLayout(
      float contentScale, PangoLayout* layout, const Color& color, bool tinted, bool hasBackground, CacheEntry& entry
  );
  // Extract logical metrics from a laid-out PangoLayout, dividing by PANGO_SCALE and by scale.
  TextMetrics metricsFromLayout(float contentScale, PangoLayout* layout) const;

  CacheEntry* lookupOrRasterize(
      float contentScale, std::string_view text, float fontSize, const TextFont& font, float maxWidth, int maxLines,
      TextAlign align, const Color& color, TextEllipsize ellipsize = TextEllipsize::End, bool useMarkup = false,
      bool coverageOnly = false
  );
  void touch(CacheMap::iterator it);
  void evict(CacheMap::iterator it);
  void evictIfNeeded();
  void clearCaches();
  // Re-read fontconfig when a font has been registered (by any surface) since the
  // last measure/draw, so newly loaded plugin fonts become resolvable here.
  void maybeSyncFontConfig();

  bool m_fontConfigInitialized = false;
  std::uint64_t m_syncedFontGeneration = 0;
  std::string m_fontFamily = "sans-serif";
  bool m_baseDirRtl = false;

  PangoFontMap* m_fontMap = nullptr;      // owned
  PangoContext* m_pangoContext = nullptr; // owned
  RenderBackend* m_backend = nullptr;
  TextureManager* m_textureManager = nullptr;

  CacheMap m_cache;
  LruList m_lru;
  std::size_t m_cacheBytes = 0;
  int m_glMaxTextureSize = 0; // lazy-queried on first rasterize

  MetricsMap m_metricsCache;
  mutable FontMetricsMap m_fontMetricsCache;

  static constexpr std::size_t kMaxCacheEntries = 512;
  static constexpr std::size_t kMaxCacheBytes = 32 * 1024 * 1024;
  static constexpr std::size_t kMaxMetricsEntries = 1024;
  static constexpr std::size_t kMaxFontMetricsEntries = 64;
};
