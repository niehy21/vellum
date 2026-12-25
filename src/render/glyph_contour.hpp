#pragma once

#include <cmath>
#include <numeric>
#include <span>

#include "vellum/render/display_list.hpp"

namespace vellum::render::detail {

// TrueType contours are cyclic. Adjacent controls imply an on-curve
// midpoint, even when that pair straddles the end of the point array.
inline void append_contour(std::span<const content::GlyphPoint> points,
                           content::VectorOutline& out) {
  using content::Point;
  if (points.empty()) {
    return;
  }
  const auto position = [](content::GlyphPoint p) { return Point{p.x, p.y}; };
  const auto midpoint = [](Point a, Point b) {
    return Point{std::midpoint(a.x, b.x), std::midpoint(a.y, b.y)};
  };
  Point start = position(points.front());
  if (points.front().on_curve) {
    points = points.subspan(1);
  } else if (points.back().on_curve) {
    start = position(points.back());
    points = points.first(points.size() - 1);
  } else {
    start = midpoint(position(points.back()), start);
  }
  out.move_to(start);
  bool pending = false;
  Point control{};
  for (const auto& p : points) {
    const auto next = position(p);
    if (pending) {
      out.quad_to(control, p.on_curve ? next : midpoint(control, next));
    } else if (p.on_curve) {
      out.line_to(next);
    }
    pending = !p.on_curve;
    control = next;
  }
  if (pending) {
    out.quad_to(control, start);
  }
  out.close();
}

inline Result<content::VectorOutline> glyph_outline(const DrawGlyphRun& run, std::uint32_t gid) {
  if (run.vector_font) {
    return run.vector_font->glyph_outline(gid);
  }
  auto tt = run.truetype->glyph_outline(gid);
  if (!tt) {
    return tt.error();
  }
  content::VectorOutline result;
  for (const auto& contour : tt.value().contours) {
    append_contour(contour, result);
  }
  return result;
}

// Text positioning already includes the text translation and rise. The
// embedded font matrix's translation still has to pass through the text axes.
inline Matrix3x2 glyph_transform(const DrawGlyphRun& run, const PositionedGlyph& glyph) {
  auto text = run.text_matrix;
  text.e = glyph.origin.x;
  text.f = glyph.origin.y;
  if (run.vector_font) {
    const auto size = Matrix3x2::scale(run.font_size, run.font_size);
    auto matrix = run.vector_font->glyph_matrix(glyph.gid);
    if (run.substituted) {
      matrix = Matrix3x2::multiply(matrix, run.font_matrix);
    }
    return Matrix3x2::multiply(matrix, Matrix3x2::multiply(size, text));
  }
  const double factor = run.font_size / run.truetype->units_per_em();
  return Matrix3x2::multiply(run.font_matrix,
                             Matrix3x2::multiply(Matrix3x2::scale(factor, factor), text));
}

// Advances omit italic overhangs and accents. Bound the full font design
// envelope when clipping pattern paint or culling glyphs in a viewport.
inline Rect glyph_ink_bounds(const DrawGlyphRun& run, const PositionedGlyph& glyph) {
  if (run.vector_font || run.truetype) {
    const auto box = run.vector_font ? run.vector_font->bbox() : run.truetype->bbox();
    if (!box.empty()) {
      return glyph_transform(run, glyph).transform_rect(box);
    }
  }
  auto m = run.text_matrix;
  m.e = glyph.origin.x;
  m.f = glyph.origin.y;
  const auto em = std::abs(run.font_size);
  return m.transform_rect({-em, -em, 2 * em, 2 * em});
}

inline Rect glyph_ink_bounds(const DrawGlyphRun& run) {
  Rect bounds;
  for (const auto& glyph : run.glyphs) {
    bounds = bounds.union_with(glyph_ink_bounds(run, glyph));
  }
  return bounds;
}

}  // namespace vellum::render::detail
