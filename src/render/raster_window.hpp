#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

#include "vellum/render/display_list.hpp"

namespace vellum::render::detail {

// Half-open absolute device coordinates, including for cropped page renders.
struct Window {
  std::uint32_t left = 0, top = 0, right = 0, bottom = 0;

  bool empty() const { return left >= right || top >= bottom; }
  std::size_t area() const {
    return empty() ? 0 : static_cast<std::size_t>(right - left) * (bottom - top);
  }
  Rect points(double scale) const {
    return {left / scale, top / scale, right / scale, bottom / scale};
  }
  Window intersect(Window w) const {
    return {std::max(left, w.left), std::max(top, w.top), std::min(right, w.right),
            std::min(bottom, w.bottom)};
  }
  Window crop(Rect box, double scale, double pad = 0) const {
    if (empty()) {
      return {};
    }
    const auto bound = [](double p, std::uint32_t lo, std::uint32_t hi) {
      return static_cast<std::uint32_t>(std::clamp<double>(p, lo, hi));
    };
    return {bound(std::floor((box.x0 - pad) * scale), left, right),
            bound(std::floor((box.y0 - pad) * scale), top, bottom),
            bound(std::ceil((box.x1 + pad) * scale), left, right),
            bound(std::ceil((box.y1 + pad) * scale), top, bottom)};
  }

  std::span<const double> trim(std::uint32_t y, std::uint32_t& x,
                               std::span<const double> span) const {
    if (y < top || y >= bottom || x >= right || empty()) {
      return {};
    }
    if (x < left) {
      span = span.subspan(std::min<std::size_t>(left - x, span.size()));
      x = left;
    }
    return span.first(std::min<std::size_t>(right - x, span.size()));
  }
};

inline bool rectangle(const Path& path) {
  using Kind = PathSegment::Kind;
  const auto& s = path.segments;
  if (s.size() < 4 || s.size() > 6 || s[0].kind != Kind::MoveTo || s[1].kind != Kind::LineTo ||
      s[2].kind != Kind::LineTo || s[3].kind != Kind::LineTo) {
    return false;
  }
  // Filling implicitly closes an open polygon. Also accept a line back to
  // the start, with or without an explicit closepath.
  const auto count = s.size() - (s.back().kind == Kind::Close ? 1U : 0U);
  if (count != 4 && !(count == 5 && s[4].kind == Kind::LineTo && s[4].p1 == s[0].p1)) {
    return false;
  }
  const auto a = s[0].p1, b = s[1].p1, c = s[2].p1, d = s[3].p1;
  return (a.x == b.x && b.y == c.y && c.x == d.x && d.y == a.y) ||
         (a.y == b.y && b.x == c.x && c.y == d.y && d.x == a.x);
}

// For an axis-aligned rectangle, only the first and last pixel of either
// axis can have partial coverage. Even a stack of fractional rectangles
// needs just four factors, since intersections can only shrink the window.
struct Border {
  float left = 1, top = 1, right = 1, bottom = 1;

  bool solid() const { return left == 1 && top == 1 && right == 1 && bottom == 1; }
  float horizontal(Window w, std::uint32_t x) const {
    return (x == w.left ? left : 1.F) * (x + 1 == w.right ? right : 1.F);
  }
  float vertical(Window w, std::uint32_t y) const {
    return (y == w.top ? top : 1.F) * (y + 1 == w.bottom ? bottom : 1.F);
  }
};

// Intersect before rounding. Clips use the same eight vertical samples as
// the polygon converter. Axis-aligned images integrate both axes exactly.
inline Border intersect_rectangle(Window& w, Rect box, double scale, bool aa, bool clip) {
  const auto edge = [&](double value, bool vertical) {
    const double p = value * scale;
    if (!aa) {
      return std::ceil(p - .5);
    }
    if (clip) {
      const double nearest = std::round(p);
      if (std::abs(p - nearest) <= 1e-4) {
        return nearest;
      }
      if (vertical) {
        return std::ceil(p * 8 - .5) / 8;
      }
    }
    return p;
  };
  const auto x0 = std::max<double>(edge(box.x0, false), w.left);
  const auto x1 = std::min<double>(edge(box.x1, false), w.right);
  const auto y0 = std::max<double>(edge(box.y0, true), w.top);
  const auto y1 = std::min<double>(edge(box.y1, true), w.bottom);
  if (!(x0 < x1 && y0 < y1)) {
    w = {};
    return {};
  }
  w = {static_cast<std::uint32_t>(x0), static_cast<std::uint32_t>(y0),
       static_cast<std::uint32_t>(std::ceil(x1)), static_cast<std::uint32_t>(std::ceil(y1))};
  return {static_cast<float>(std::min(x1, w.left + 1.) - x0),
          static_cast<float>(std::min(y1, w.top + 1.) - y0),
          w.right - w.left == 1 ? 1.F : static_cast<float>(x1 - (w.right - 1)),
          w.bottom - w.top == 1 ? 1.F : static_cast<float>(y1 - (w.bottom - 1))};
}

struct Clip {
  Window window;
  Border border{};
  // One-based index of the last general mask on this layer. Scissors
  // inherit its storage without copying it or applying its alpha twice.
  std::size_t mask_depth = 0;
  std::vector<float> pixels{};

  std::size_t index(std::uint32_t x, std::uint32_t y) const {
    return static_cast<std::size_t>(y - window.top) * (window.right - window.left) +
           (x - window.left);
  }

  void inherit(const Clip& parent) {
    mask_depth = parent.mask_depth;
    if (window.left == parent.window.left) {
      border.left *= parent.border.left;
    }
    if (window.top == parent.window.top) {
      border.top *= parent.border.top;
    }
    if (window.right == parent.window.right) {
      border.right *= parent.border.right;
    }
    if (window.bottom == parent.window.bottom) {
      border.bottom *= parent.border.bottom;
    }
  }
};

}  // namespace vellum::render::detail
