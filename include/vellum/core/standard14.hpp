#pragma once

/**
 * @file vellum/core/standard14.hpp
 * @ingroup vellum_core
 * @brief Built-in Standard 14 PDF typeface metrics and Adobe Glyph List widths.
 */

#include <cstdint>
#include <string_view>

namespace vellum::core {

/// Adobe metrics in thousandths of an em. Symbol and ZapfDingbats have no
/// typographic heights in their AFMs, so use the vertical FontBBox limits
/// for ascent/descent and leave cap_height at zero.
struct Standard14Metrics {
  std::string_view name;  // Canonical PostScript name.
  int ascent;
  int descent;
  int cap_height;
  std::uint32_t flags;  // PDF FontDescriptor /Flags. ForceBold is separate from font weight.
  bool is_bold;
  bool is_italic;

  /// Lookup by PostScript glyph name, independent of encoding. Zero if absent.
  [[nodiscard]] int width(std::string_view glyph_name) const noexcept;
};

/// Recognizes common platform aliases and six-letter PDF subset prefixes.
/// Returns immutable, process-lifetime data, or nullptr for unknown fonts.
[[nodiscard]] const Standard14Metrics* standard14_metrics(std::string_view base_font) noexcept;

}  // namespace vellum::core
