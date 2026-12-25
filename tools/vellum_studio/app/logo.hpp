#pragma once

namespace vellum::studio {

// The two leaves of the open book, in unit coordinates. The title bar and
// the small native window icons share these outlines.
struct LogoLeaf {
  float left, right, top_left, top_right, bottom_left, bottom_right;

  bool contains(float x, float y) const {
    if (x < left || x > right)
      return false;
    const float t = (x - left) / (right - left);
    return y >= top_left + t * (top_right - top_left) &&
           y <= bottom_left + t * (bottom_right - bottom_left);
  }
};

inline constexpr LogoLeaf logo_left{0.05f, 0.42f, 0.15f, 0.29f, 0.76f, 0.95f};
inline constexpr LogoLeaf logo_right{0.53f, 0.95f, 0.29f, 0.05f, 0.95f, 0.75f};

}  // namespace vellum::studio
