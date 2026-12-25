#pragma once

/**
 * @file vellum/doc/stamping.hpp
 * @ingroup vellum_doc
 * @brief Page marking operations: text/image watermarks, templated headers/footers, and Bates numbering.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "vellum/doc/font_embed.hpp"

namespace vellum::doc {

/// Positions and margins are relative to the visible, rotated page. Distances
/// and font sizes are in points. Text and template substitutions are UTF-8.
enum class StampPosition {
  TopLeft,
  TopCenter,
  TopRight,
  BottomLeft,
  BottomCenter,
  BottomRight,
  Center
};
enum class StampOrder { Underlay, Overlay };

struct WatermarkOptions {
  std::string text{};
  std::vector<std::byte> image{};  // PNG or JPEG. Supply exactly one of text and image.
  std::string page_range{};
  FontSpec font{FontKind::Builtin, "Helvetica-Bold"};
  double font_size = 48;
  std::array<double, 3> color_rgb{0.4, 0.4, 0.4};
  double angle = 45;  // Counterclockwise in the viewer.
  double opacity = 0.3;
  double scale = 1;  // At scale 1, one image pixel occupies one point.
  StampPosition position = StampPosition::Center;
  double margin_x = 24;
  double margin_y = 24;
  bool tiled = false;  // Repeat on a centered grid with margins as gutters.
  StampOrder order = StampOrder::Overlay;
};

struct HeaderFooterOptions {
  // Top left, center, right followed by bottom left, center, right.
  // Supports {page} (one-based document index), {total}, {date}, {filename}.
  std::array<std::string, 6> slots{};
  std::string filename{};  // Documents can be opened from memory. Supplied by the caller.
  std::string date{};      // Defaults to the current local date, YYYY-MM-DD.
  std::string page_range{};
  FontSpec font{FontKind::Builtin, "Helvetica"};
  double font_size = 10;
  std::array<double, 3> color_rgb{};
  double margin_x = 24;
  double margin_y = 24;
};

struct BatesOptions {
  std::string prefix{};
  std::uint64_t start_number = 1;
  unsigned digits = 6;  // Minimum width. Larger numbers are never truncated.
  std::string suffix{};
  StampPosition position = StampPosition::BottomRight;
  std::string page_range{};
  FontSpec font{FontKind::Builtin, "Helvetica"};
  double font_size = 10;
  std::array<double, 3> color_rgb{};
  double margin_x = 24;
  double margin_y = 24;
};

/// Each operation is atomic. Empty page_range selects all pages. Otherwise use
/// parse_page_range notation. Each page is stamped once, in first-occurrence
/// order for Bates numbering. Missing glyphs use supplemental system subsets.
[[nodiscard]] Result<void> add_watermark(Document& doc, const WatermarkOptions& options);
[[nodiscard]] Result<void> add_header_footer(Document& doc, const HeaderFooterOptions& options);
[[nodiscard]] Result<void> add_bates(Document& doc, const BatesOptions& options);

}  // namespace vellum::doc
