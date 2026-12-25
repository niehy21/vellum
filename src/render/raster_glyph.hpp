#pragma once

#include <array>
#include <compare>
#include <map>
#include <optional>
#include <utility>

#include "raster_scan.hpp"

namespace vellum::render::detail {

struct GlyphPaths {
  Polylines contours;
  Polylines centerlines;  // The single-line font has a separate stroke path.
};

// Vellum's substitute lettering, in visual page space. Shared with SVG
// annotation appearances when a PDF supplies metrics but no font program.
[[nodiscard]] Result<GlyphPaths> lettering(const DrawGlyphRun& run, const PositionedGlyph& glyph,
                                           double scale, const SecurityLimits& limits);

struct GlyphMaskView {
  std::int64_t left, top;
  std::uint32_t width, height;
  std::span<const std::uint8_t> pixels;
};

// A worker borrows the fonts owned by the immutable display list. The mask
// holds coverage only, so it is independent of paint, clipping and backdrop.
class GlyphCache {
public:
  GlyphCache(double scale, bool aa, const SecurityLimits& limits,
             std::atomic_size_t& crossings_left);

  [[nodiscard]] Result<GlyphPaths> paths(const DrawGlyphRun& run, const PositionedGlyph& glyph);

  // An absent mask requests the regular vector path. A returned view remains
  // valid until the next mask lookup, including when the cache is full.
  [[nodiscard]] Result<std::optional<GlyphMaskView>> mask(const DrawGlyphRun& run,
                                                          const PositionedGlyph& glyph);

private:
  using GlyphKey = std::pair<std::uintptr_t, std::uint32_t>;
  struct MaskKey {
    GlyphKey glyph;
    std::array<double, 4> linear;
    unsigned phase_x, phase_y;
    auto operator<=>(const MaskKey&) const = default;
  };
  struct Mask {
    std::int64_t left, top;
    std::uint32_t width, height;
    std::vector<std::uint8_t> pixels;
  };
  [[nodiscard]] Result<const content::VectorOutline*> outline(const DrawGlyphRun& run, GlyphKey key,
                                                              content::VectorOutline& temporary);

  double scale_;
  SecurityLimits limits_;
  ScanConverter scan_;
  std::size_t entry_limit_, byte_limit_;
  std::size_t outline_bytes_ = 0, mask_bytes_ = 0;
  std::map<GlyphKey, std::optional<content::VectorOutline>> outlines_;
  std::map<MaskKey, Mask> masks_;
};

}  // namespace vellum::render::detail
