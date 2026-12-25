#include "raster_geometry.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <numbers>
#include <numeric>
#include <span>
#include <utility>

namespace vellum::render::detail {
namespace {

constexpr double tolerance_px = 1.0 / 16;
constexpr double pi = std::numbers::pi;

Error geometry_limit() {
  return {ErrorCode::ContainerLimitExceeded, 0, "Raster geometry expansion limit exceeded"};
}

Error invalid_geometry() {
  return {ErrorCode::SyntaxError, 0, "Invalid path or stroke geometry"};
}

std::size_t point_limit(const SecurityLimits& limits) {
  return std::min(limits.max_container_elements,
                  limits.max_decompressed_bytes / (sizeof(Point) + sizeof(Polyline)));
}

bool finite(Point p) {
  return std::isfinite(p.x) && std::isfinite(p.y);
}

Point operator+(Point a, Point b) {
  return {a.x + b.x, a.y + b.y};
}

Point operator-(Point a, Point b) {
  return {a.x - b.x, a.y - b.y};
}

Point operator*(Point p, double s) {
  return {p.x * s, p.y * s};
}

Point midpoint(Point a, Point b) {
  return {std::midpoint(a.x, b.x), std::midpoint(a.y, b.y)};
}

double length(Point v) {
  return std::hypot(v.x, v.y);
}

double dot(Point a, Point b) {
  return a.x * b.x + a.y * b.y;
}

// A Bezier lies in its control hull. Measure distance to the finite chord
// (including both ends) so loops and collinear overshoots still subdivide.
bool cubic(std::vector<Point>& points, Point a, Point b, Point c, Point d, double tolerance,
           std::size_t& remaining, unsigned depth = 0) {
  if (!remaining) {
    return false;
  }
  const auto chord = d - a;
  const auto size = length(chord);
  const auto near_chord = [&](Point p) {
    const double t = size > 0 ? std::clamp(dot(p - a, chord) / size / size, 0., 1.) : 0;
    return length((p - a) - chord * t) <= tolerance;
  };
  if (near_chord(b) && near_chord(c)) {
    points.push_back(d);
    --remaining;
    return true;
  }
  if (depth == 24) {
    return false;
  }
  const auto ab = midpoint(a, b), bc = midpoint(b, c), cd = midpoint(c, d);
  const auto abc = midpoint(ab, bc), bcd = midpoint(bc, cd);
  const auto middle = midpoint(abc, bcd);
  return cubic(points, a, ab, abc, middle, tolerance, remaining, depth + 1) &&
         cubic(points, middle, bcd, cd, d, tolerance, remaining, depth + 1);
}

struct Dash {
  std::span<const double> lengths;
  std::size_t index = 0;
  double remaining = 0;
  double longest = 0;
  bool on = true;

  void next() {
    index = (index + 1) % lengths.size();
    remaining = lengths[index];
    on = !on;
  }
};

Result<Dash> initial_dash(const StrokeStyle& style) {
  Dash dash{style.dash_array};
  if (dash.lengths.empty()) {
    return dash;
  }
  double period = 0;
  for (const auto n : dash.lengths) {
    if (!(n >= 0)) {
      return invalid_geometry();
    }
    dash.longest = std::max(dash.longest, n);
    period += n;
  }
  if (dash.lengths.size() % 2) {
    period *= 2;  // An odd-length array reverses its on/off sense each cycle.
  }
  if (!std::isfinite(period) || period == 0 || !std::isfinite(style.dash_phase)) {
    return invalid_geometry();
  }
  double phase = std::fmod(style.dash_phase, period);
  if (phase < 0) {
    phase += period;
  }
  dash.remaining = dash.lengths.front();
  while (phase > 0 && phase >= dash.remaining) {
    phase -= dash.remaining;
    dash.next();
    if (dash.index == 0 && dash.on) {
      // Rounding at the period boundary can leave a small residue.
      return dash;
    }
  }
  dash.remaining -= phase;
  return dash;
}

// Each subpath starts at the original phase. Keep a dash continuous across
// vertices, and retain zero-length "on" entries (round-capped dotted lines).
Result<Polylines> split(const Polyline& line, Dash dash, std::size_t& steps) {
  Polylines pieces;
  bool continuing = false;
  const auto& p = line.points;
  const auto edges = line.closed ? p.size() : p.size() - 1;
  for (std::size_t i = 0; i < edges; ++i) {
    const auto a = p[i], b = p[(i + 1) % p.size()];
    const auto size = length(b - a);
    if (!std::isfinite(size)) {
      return invalid_geometry();
    }
    // Reject microscopic patterns on huge edges before allocating pieces.
    if (size > static_cast<double>(steps) * dash.longest) {
      return geometry_limit();
    }
    Point start = a;
    double position = 0;
    while (position < size || (i + 1 == edges && dash.remaining == 0)) {
      if (!steps) {
        return geometry_limit();
      }
      --steps;
      const auto left = size - position;
      const bool at_boundary = dash.remaining <= left;
      const bool at_vertex = dash.remaining >= left;
      const auto next = at_vertex ? size : position + dash.remaining;
      if (next == position && dash.remaining > 0) {
        return geometry_limit();
      }
      const auto end = at_vertex ? b : a + (b - a) * (next / size);
      if (dash.on) {
        if (!continuing) {
          pieces.emplace_back().points.push_back(start);
        }
        if (pieces.back().points.back() != end) {
          pieces.back().points.push_back(end);
        }
      }
      continuing = dash.on && !at_boundary;
      if (at_boundary) {
        dash.next();
      } else {
        dash.remaining -= left;
      }
      start = end;
      position = next;
    }
  }
  // A closed subpath can have a single dash spanning its first vertex.
  if (line.closed && !pieces.empty() && pieces.front().points.front() == p.front() &&
      pieces.back().points.back() == p.front()) {
    auto& first = pieces.front();
    if (pieces.size() == 1) {
      first.closed = true;
      if (first.points.size() > 1) {
        first.points.pop_back();
      }
    } else {
      auto& last = pieces.back().points;
      last.insert(last.end(), first.points.begin() + 1, first.points.end());
      pieces.erase(pieces.begin());
    }
  }
  return pieces;
}

// Emit segment rectangles and just the exterior wedges at joins. All the
// pieces wind the same way, so self-crossings and overlaps take paint once.
struct Outline {
  const StrokeStyle& style;
  double radius;
  double arc_step;
  std::size_t remaining;
  Polylines polygons;

  bool polygon(std::initializer_list<Point> vertices) {
    if (vertices.size() > remaining) {
      return false;
    }
    remaining -= vertices.size();
    polygons.push_back({vertices, true});
    return true;
  }

  bool sector(Point center, Point from, Point to, double angle) {
    const double count = std::ceil(angle / arc_step);
    if (!(count >= 1) || count + 2 > static_cast<double>(remaining)) {
      return false;
    }
    const auto n = static_cast<std::size_t>(count);
    remaining -= n + 2;
    auto& piece = polygons.emplace_back();
    piece.closed = true;
    auto& points = piece.points;
    points.reserve(n + 2);
    points.push_back(center);
    points.push_back(center + from * radius);
    for (std::size_t i = 1; i < n; ++i) {
      const auto a = angle * static_cast<double>(i) / count;
      const auto u = std::cos(a), v = std::sin(a);
      const Point offset{from.x * u - from.y * v, from.y * u + from.x * v};
      points.push_back(center + offset * radius);
    }
    points.push_back(center + to * radius);
    return true;
  }

  bool join(Point center, Point prev, Point next) {
    const double turn = prev.x * next.y - prev.y * next.x;
    const double cosine = dot(prev, next);
    if (turn == 0 && (cosine >= 0 || style.join != LineJoin::Round)) {
      return true;
    }
    const Point from = turn < 0 ? next : prev * -1;
    const Point to = turn < 0 ? prev : next * -1;
    if (style.join == LineJoin::Round) {
      return sector(center, from, to, std::atan2(std::abs(turn), cosine));
    }
    const auto a = center + from * radius;
    const auto b = center + to * radius;
    if (style.join == LineJoin::Miter) {
      // The sum of the unit normals has length 2*cos(turn_angle/2).
      const auto bisector = from + to;
      const double size = length(bisector);
      if (size > 0 && 2 / size <= style.miter_limit) {
        const auto tip = center + bisector * (2 * radius / size / size);
        return polygon({center, a, tip, b});
      }
    }
    return polygon({center, a, b});
  }

  bool draw(const Polyline& line) {
    const auto& p = line.points;
    if (p.size() == 1) {
      return style.cap != LineCap::Round || sector(p.front(), {1, 0}, {1, 0}, 2 * pi);
    }
    Point first{}, prev{};
    const auto edges = line.closed ? p.size() : p.size() - 1;
    for (std::size_t i = 0; i < edges; ++i) {
      auto a = p[i], b = p[(i + 1) % p.size()];
      const auto delta = b - a;
      const auto size = length(delta);
      if (!(size > 0) || !std::isfinite(size)) {
        return false;
      }
      const Point tangent{delta.x / size, delta.y / size};
      const Point normal{-tangent.y, tangent.x};
      if (i == 0) {
        first = normal;
      } else if (!join(a, prev, normal)) {
        return false;
      }
      if (!line.closed && style.cap == LineCap::Square) {
        if (i == 0) {
          a = a - tangent * radius;
        }
        if (i + 1 == edges) {
          b = b + tangent * radius;
        }
      }
      const auto offset = normal * radius;
      if (!polygon({a - offset, b - offset, b + offset, a + offset})) {
        return false;
      }
      prev = normal;
    }
    if (line.closed) {
      return join(p.front(), prev, first);
    }
    return style.cap != LineCap::Round ||
           (sector(p.front(), first, first * -1, pi) && sector(p.back(), prev * -1, prev, pi));
  }
};

}  // namespace

Result<Polylines> flatten(const Path& path, double scale, const SecurityLimits& limits) {
  using Kind = PathSegment::Kind;
  Polylines lines;
  auto remaining = point_limit(limits);
  if (path.segments.size() > limits.max_container_elements) {
    return geometry_limit();
  }
  for (const auto& segment : path.segments) {
    if (segment.kind != Kind::MoveTo && lines.empty()) {
      return invalid_geometry();
    }
    if (segment.kind == Kind::Close) {
      lines.back().closed = true;
      continue;
    }
    if (!finite(segment.p1) ||
        (segment.kind == Kind::CubicTo && (!finite(segment.p2) || !finite(segment.p3)))) {
      return invalid_geometry();
    }
    if (segment.kind == Kind::MoveTo) {
      lines.emplace_back();
    } else if (lines.back().closed) {
      // closepath resets the current point to the start of the subpath.
      if (!remaining) {
        return geometry_limit();
      }
      --remaining;
      const auto start = lines.back().points.front();
      lines.emplace_back().points.push_back(start);
    }
    auto& points = lines.back().points;
    if (segment.kind == Kind::CubicTo) {
      if (!cubic(points, points.back(), segment.p1, segment.p2, segment.p3, tolerance_px / scale,
                 remaining)) {
        return geometry_limit();
      }
    } else {
      if (!remaining) {
        return geometry_limit();
      }
      --remaining;
      points.push_back(segment.p1);
    }
  }
  return lines;
}

Result<Polylines> stroke_outline(const Polylines& lines, const StrokeStyle& style, double scale,
                                 const SecurityLimits& limits) {
  if (style.dash_array.size() > limits.max_container_elements) {
    return geometry_limit();
  }
  auto dash = initial_dash(style);
  if (!dash) {
    return dash.error();
  }
  auto pen = style.pen_transform;
  pen.e = pen.f = 0;
  const auto inverse = pen.invert();
  if (!inverse || !std::isfinite(style.line_width) || style.line_width < 0 ||
      !std::isfinite(style.miter_limit)) {
    return invalid_geometry();
  }
  const bool hairline = style.line_width == 0;
  const auto radius = hairline ? 0.5 / scale : style.line_width * 0.5;
  // Upper bound the device radius with the pen's Frobenius norm. The
  // sagitta of an arc segment of angle a is 2*r*sin(a/4)^2.
  const auto norm = std::hypot(std::hypot(pen.a, pen.b), std::hypot(pen.c, pen.d));
  const auto r = hairline ? 0.5 : radius * scale * norm;
  const auto step =
      std::min(pi / 4, 4 * std::asin(std::sqrt(std::min(1., tolerance_px / (2 * r)))));
  auto steps = point_limit(limits);
  Outline outline{style, radius, step, steps, {}};
  for (const auto& line : lines) {
    if (line.points.empty() || (line.points.size() == 1 && !line.closed)) {
      continue;
    }
    // Widths and dash lengths are measured in the circular pen frame.
    Polyline local{{}, line.closed};
    local.points.reserve(line.points.size());
    for (const auto p : line.points) {
      const auto q = inverse->transform_point(p);
      if (!finite(q)) {
        return invalid_geometry();
      }
      if (local.points.empty() || local.points.back() != q) {
        local.points.push_back(q);
      }
    }
    if (line.closed && local.points.size() > 1 && local.points.back() == local.points.front()) {
      local.points.pop_back();
    }
    const auto draw = [&](Polyline& piece) {
      // A PDF hairline has a circular, one-device-pixel pen even under skew.
      if (hairline) {
        for (auto& p : piece.points) {
          p = pen.transform_point(p);
        }
      }
      return outline.draw(piece);
    };
    if (style.dash_array.empty() || local.points.size() == 1) {
      if (dash.value().on && !draw(local)) {
        return geometry_limit();
      }
    } else {
      auto pieces = split(local, dash.value(), steps);
      if (!pieces) {
        return pieces.error();
      }
      for (auto& piece : pieces.value()) {
        if (!draw(piece)) {
          return geometry_limit();
        }
      }
    }
  }
  for (auto& polygon : outline.polygons) {
    for (auto& p : polygon.points) {
      if (!hairline) {
        p = pen.transform_point(p);
      }
      if (!finite(p)) {
        return invalid_geometry();
      }
    }
  }
  return std::move(outline.polygons);
}

}  // namespace vellum::render::detail
