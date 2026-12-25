#pragma once

/**
 * @file vellum/content/geometry.hpp
 * @ingroup vellum_content
 * @brief 2D PDF geometric primitives: Point, Rect, and affine Matrix3x2.
 */

#include <algorithm>
#include <cmath>
#include <optional>

namespace vellum::content {

struct Point {
  double x = 0.0;
  double y = 0.0;

  bool operator==(const Point&) const = default;
};

/// Axis-aligned bounds. Touching edges contain points but have no intersection area.
struct Rect {
  double x0 = 0.0;
  double y0 = 0.0;
  double x1 = 0.0;
  double y1 = 0.0;

  bool operator==(const Rect&) const = default;

  [[nodiscard]] constexpr double width() const noexcept { return x1 - x0; }
  [[nodiscard]] constexpr double height() const noexcept { return y1 - y0; }
  [[nodiscard]] constexpr bool empty() const noexcept { return x1 <= x0 || y1 <= y0; }

  [[nodiscard]] constexpr bool contains(double x, double y) const noexcept {
    return !empty() && x0 <= x && x <= x1 && y0 <= y && y <= y1;
  }
  [[nodiscard]] constexpr bool contains(Point p) const noexcept { return contains(p.x, p.y); }

  [[nodiscard]] constexpr bool intersects(Rect other) const noexcept {
    return std::max(x0, other.x0) < std::min(x1, other.x1) &&
           std::max(y0, other.y0) < std::min(y1, other.y1);
  }

  [[nodiscard]] constexpr Rect union_with(Rect other) const noexcept {
    if (empty()) {
      return other;
    }
    if (other.empty()) {
      return *this;
    }
    return {std::min(x0, other.x0), std::min(y0, other.y0), std::max(x1, other.x1),
            std::max(y1, other.y1)};
  }
};

/// PDF row-vector convention. [x y 1] multiplies the rows [a b 0], [c d 0], [e f 1].
struct Matrix3x2 {
  double a = 1.0;
  double b = 0.0;
  double c = 0.0;
  double d = 1.0;
  double e = 0.0;
  double f = 0.0;

  bool operator==(const Matrix3x2&) const = default;

  [[nodiscard]] static constexpr Matrix3x2 identity() noexcept { return {}; }
  [[nodiscard]] static constexpr Matrix3x2 translate(double tx, double ty) noexcept {
    return {1, 0, 0, 1, tx, ty};
  }
  [[nodiscard]] static constexpr Matrix3x2 scale(double sx, double sy) noexcept {
    return {sx, 0, 0, sy, 0, 0};
  }
  [[nodiscard]] static Matrix3x2 rotate(double radians) noexcept {
    const double cosine = std::cos(radians);
    const double sine = std::sin(radians);
    return {cosine, sine, -sine, cosine, 0, 0};
  }

  /// A point passes through lhs first, then rhs.
  [[nodiscard]] static constexpr Matrix3x2 multiply(const Matrix3x2& lhs,
                                                    const Matrix3x2& rhs) noexcept {
    return {lhs.a * rhs.a + lhs.b * rhs.c,         lhs.a * rhs.b + lhs.b * rhs.d,
            lhs.c * rhs.a + lhs.d * rhs.c,         lhs.c * rhs.b + lhs.d * rhs.d,
            lhs.e * rhs.a + lhs.f * rhs.c + rhs.e, lhs.e * rhs.b + lhs.f * rhs.d + rhs.f};
  }

  [[nodiscard]] constexpr Point transform_point(double x, double y) const noexcept {
    return {a * x + c * y + e, b * x + d * y + f};
  }
  [[nodiscard]] constexpr Point transform_point(Point p) const noexcept {
    return transform_point(p.x, p.y);
  }
  [[nodiscard]] constexpr Rect transform_rect(Rect rect) const noexcept {
    const auto p = transform_point(rect.x0, rect.y0);
    const auto q = transform_point(rect.x1, rect.y0);
    const auto r = transform_point(rect.x0, rect.y1);
    const auto s = transform_point(rect.x1, rect.y1);
    return {std::min({p.x, q.x, r.x, s.x}), std::min({p.y, q.y, r.y, s.y}),
            std::max({p.x, q.x, r.x, s.x}), std::max({p.y, q.y, r.y, s.y})};
  }

  [[nodiscard]] constexpr double determinant() const noexcept { return a * d - b * c; }

  [[nodiscard]] std::optional<Matrix3x2> invert() const noexcept {
    const double det = determinant();
    if (det == 0 || !std::isfinite(det)) {
      return std::nullopt;
    }
    Matrix3x2 inverse{d / det, -b / det, -c / det, a / det, 0, 0};
    const auto offset = inverse.transform_point(-e, -f);
    if (!std::isfinite(offset.x) || !std::isfinite(offset.y)) {
      return std::nullopt;
    }
    inverse.e = offset.x;
    inverse.f = offset.y;
    return inverse;
  }
};

}  // namespace vellum::content
