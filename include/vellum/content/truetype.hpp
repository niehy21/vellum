#pragma once

/**
 * @file vellum/content/truetype.hpp
 * @ingroup vellum_content
 * @brief Pure C++20 TrueType/OpenType SFNT outline and metric parser.
 */

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "vellum/content/geometry.hpp"
#include "vellum/core/result.hpp"

namespace vellum::content {

struct GlyphPoint {
  double x = 0;
  double y = 0;
  bool on_curve = false;

  bool operator==(const GlyphPoint&) const = default;
};

/// Unhinted, closed quadratic contours in font units. Consecutive off-curve
/// points imply an on-curve midpoint, including across the closing edge.
struct GlyphOutline {
  std::vector<std::vector<GlyphPoint>> contours;
};

/// Owns the extracted tables, so the decoded FontFile2 buffer can be released.
/// A collection defaults to its first face. CFF faces can provide metrics and cmap.
class TrueTypeFont {
public:
  [[nodiscard]] static Result<TrueTypeFont> parse(std::span<const std::byte> data,
                                                  SecurityLimits limits = {},
                                                  std::size_t face_index = 0);

  [[nodiscard]] std::uint16_t units_per_em() const noexcept { return units_per_em_; }
  [[nodiscard]] std::uint16_t num_glyphs() const noexcept { return num_glyphs_; }
  [[nodiscard]] std::size_t number_of_h_metrics() const noexcept { return advances_.size(); }
  [[nodiscard]] std::int16_t index_to_loc_format() const noexcept { return loca_format_; }
  [[nodiscard]] Rect bbox() const noexcept { return bbox_; }
  [[nodiscard]] std::int16_t ascent() const noexcept { return ascent_; }
  [[nodiscard]] std::int16_t descent() const noexcept { return descent_; }
  [[nodiscard]] std::optional<std::int16_t> typo_ascender() const noexcept {
    return typo_ascender_;
  }
  [[nodiscard]] std::optional<std::int16_t> typo_descender() const noexcept {
    return typo_descender_;
  }
  [[nodiscard]] std::uint16_t weight_class() const noexcept { return weight_; }
  [[nodiscard]] bool is_bold() const noexcept { return bold_; }
  [[nodiscard]] bool is_italic() const noexcept { return italic_; }
  [[nodiscard]] bool is_fixed_pitch() const noexcept { return fixed_pitch_; }
  [[nodiscard]] double italic_angle() const noexcept { return italic_angle_; }

  /// An out-of-range GID has zero width. GID 0 is the font's .notdef glyph.
  [[nodiscard]] std::uint16_t advance_width(std::uint32_t gid) const noexcept;
  [[nodiscard]] double advance_width_1000(std::uint32_t gid) const noexcept;
  [[nodiscard]] std::uint16_t unicode_to_gid(std::uint32_t codepoint) const noexcept;
  /// Interpret a simple font's unencoded byte in the selected cmap. Retain
  /// its exact Unicode value even when the GID is shared by multiple scalars.
  [[nodiscard]] std::optional<std::uint32_t> byte_to_unicode(std::uint8_t code) const noexcept;
  [[nodiscard]] std::optional<std::uint32_t> gid_to_unicode(std::uint32_t gid) const noexcept;
  [[nodiscard]] Result<GlyphOutline> glyph_outline(std::uint32_t gid) const;

private:
  TrueTypeFont() = default;
  // Consecutive codepoints that select consecutive (non-zero) glyph IDs.
  // Even a full Unicode run is bounded by the 16-bit glyph count in maxp.
  struct CmapRange {
    std::uint32_t first;
    std::uint16_t gid;
    std::uint16_t length;
    [[nodiscard]] std::uint32_t last() const noexcept { return first + length - 1; }
  };
  [[nodiscard]] Result<void> read_cmap(std::span<const std::byte> data);

  SecurityLimits limits_{};
  std::uint16_t units_per_em_ = 0;
  std::uint16_t num_glyphs_ = 0;
  std::int16_t loca_format_ = 0;
  Rect bbox_{};
  std::int16_t ascent_ = 0;
  std::int16_t descent_ = 0;
  std::optional<std::int16_t> typo_ascender_;
  std::optional<std::int16_t> typo_descender_;
  std::uint16_t weight_ = 400;
  bool bold_ = false;
  bool italic_ = false;
  bool fixed_pitch_ = false;
  bool mac_roman_ = false;
  double italic_angle_ = 0;
  std::vector<std::uint16_t> advances_;
  std::vector<CmapRange> cmap_;
  std::vector<std::uint32_t> reverse_cmap_;
  std::vector<std::uint32_t> loca_;
  std::vector<std::byte> glyf_;
};

}  // namespace vellum::content
