#pragma once

/**
 * @file vellum/render/svg_backend.hpp
 * @ingroup vellum_render
 * @brief Device-independent vector SVG 1.1 page renderer.
 */

#include <cstddef>
#include <string>

#include "vellum/render/display_list.hpp"

namespace vellum::render {

struct SvgRenderOptions {
  bool embed_truetype_paths = true;  // All embedded TrueType, Type 1 and CFF outlines.
  int precision = 3;  // Fractional decimal places, clamped to [0, 15].
};

/// Serialize a visual-coordinate display list to self-contained UTF-8 SVG.
[[nodiscard]] Result<std::string> render_svg(const DisplayList& list,
                                             const SvgRenderOptions& opts = {});

/// Page indices start at zero, as in build_display_list.
[[nodiscard]] Result<std::string> render_page_svg(const doc::Document& doc, std::size_t page_index,
                                                  const SvgRenderOptions& opts = {},
                                                  ResourceCache* cache = nullptr);

}  // namespace vellum::render
