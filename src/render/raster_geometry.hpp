#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

#include "vellum/render/display_list.hpp"

namespace vellum::render::detail {

struct Polyline {
  std::vector<Point> points;
  bool closed = false;
};
using Polylines = std::vector<Polyline>;

// Include square caps, miter joins and anisotropic pen transforms.
inline double stroke_padding(const StrokeStyle& pen, double scale) {
  const auto& m = pen.pen_transform;
  const auto norm = std::max(std::hypot(m.a, m.c), std::hypot(m.b, m.d));
  const auto radius = pen.line_width == 0 ? .5 / scale : .5 * pen.line_width * norm;
  return radius * (pen.join == LineJoin::Miter ? std::max(2., pen.miter_limit) : 2.);
}

// Both operations keep coordinates in page space. Scale converts points to
// pixels for the flatness test, round pen tessellation and zero-width lines.
[[nodiscard]] Result<Polylines> flatten(const Path& path, double scale,
                                        const SecurityLimits& limits);

// The polygons share a winding so one NonZero fill takes their union.
[[nodiscard]] Result<Polylines> stroke_outline(const Polylines& lines, const StrokeStyle& style,
                                               double scale, const SecurityLimits& limits);

}  // namespace vellum::render::detail
