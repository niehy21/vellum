#pragma once

/**
 * @file vellum/render/rasterizer.hpp
 * @ingroup vellum_render
 * @brief Headless antialiased software PDF rasterizer supporting blend modes, shadings, patterns, and tiled zooming.
 */

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "vellum/render/display_list.hpp"

namespace vellum::render {

struct RasterOptions {
  double dpi = 72.0;
  RgbaColor background{1, 1, 1, 1};
  std::uint32_t max_dimension = 16384;
  std::size_t max_pixels = 64ULL * 1024ULL * 1024ULL;
  bool enable_antialiasing = true;
  /// Visual page points, measured from the top left. Rounded out to whole pixels.
  std::optional<Rect> region_pt{};
  /// Native band workers. Zero selects up to eight, one runs on the calling thread.
  unsigned max_threads = 0;
};

struct TileResult {
  Pixmap pixmap;
  Rect covered_pt;
  int dpi;
};

/// Top-down straight RGBA8. Each dimension rounds up to a whole device pixel.
[[nodiscard]] Result<Pixmap> rasterize(const DisplayList& list, const RasterOptions& opts = {});

/// Use the originating document's limits when rendering a cached list.
[[nodiscard]] Result<Pixmap> rasterize(const DisplayList& list, const RasterOptions& opts,
                                       const SecurityLimits& limits);

/// Return the exact pixel footprint for compositing over a lower resolution page.
[[nodiscard]] Result<TileResult> rasterize_region(const DisplayList& list, int dpi, Rect region_pt,
                                                  const RasterOptions& opts = {},
                                                  const SecurityLimits& limits = {});

/// Page indices are zero-based. Page rendering also honors the document's security budgets.
[[nodiscard]] Result<Pixmap> render_page_pixmap(const doc::Document& doc, std::size_t page_index,
                                                const RasterOptions& opts = {},
                                                ResourceCache* cache = nullptr);

[[nodiscard]] Result<std::vector<std::byte>> render_page_png(const doc::Document& doc,
                                                             std::size_t page_index,
                                                             const RasterOptions& opts = {},
                                                             ResourceCache* cache = nullptr);

}  // namespace vellum::render
