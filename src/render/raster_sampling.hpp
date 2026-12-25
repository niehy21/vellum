#pragma once

#include <optional>
#include <span>

#include "vellum/render/display_list.hpp"

namespace vellum::render::detail {

// Premultiplied sRGB until the final conversion to straight RGBA8.
struct Pixel {
  float r = 0, g = 0, b = 0, a = 0;

  static Pixel from(RgbaColor c) { return {c.r * c.a, c.g * c.a, c.b * c.a, c.a}; }
  RgbaColor straight() const {
    return a > 0 ? RgbaColor{r / a, g / a, b / a, a} : RgbaColor{0, 0, 0, 0};
  }
  Pixel operator*(float k) const { return {r * k, g * k, b * k, a * k}; }
  Pixel operator+(Pixel p) const { return {r + p.r, g + p.g, b + p.b, a + p.a}; }
};

inline float luminosity(RgbaColor c) {
  return .30F * c.r + .59F * c.g + .11F * c.b;
}

Pixel blend(Pixel source, Pixel backdrop, BlendMode mode);

/// One area-filtered level, shared by all bands in a rasterization. Only
/// texels needed by the output window (plus a bilinear border) are stored.
class ImageSampler {
public:
  explicit ImageSampler(const DrawImage& command)
      : source_(command.image),
        width_(source_.width),
        height_(source_.height),
        interpolate_(command.interpolate) {}
  [[nodiscard]] Result<void> prepare(const Matrix3x2& inverse, double scale, Rect window,
                                     std::size_t& remaining);
  [[nodiscard]] Pixel sample(Point uv) const;

  struct Column {
    std::uint32_t first, second;
    float weight;
  };
  void columns(std::span<Column> out, std::uint32_t left, const Matrix3x2& inverse,
               double scale) const;
  void sample_row(std::span<Pixel> out, std::span<const Column> columns, double v) const;

private:
  const Pixmap& source_;
  Pixmap level_;
  std::uint32_t width_, height_, left_ = 0, top_ = 0;
  bool interpolate_;
};

class Gradient {
public:
  explicit Gradient(const AxialShading& s);
  explicit Gradient(const RadialShading& s);

  [[nodiscard]] bool valid() const;
  [[nodiscard]] bool intersects(Rect bounds) const;
  [[nodiscard]] std::optional<Pixel> sample(Point p) const;

private:
  std::optional<double> parameter(Point p) const;

  std::span<const GradientStop> stops_;
  Point start_, delta_;
  double radius_, dr_, coefficient_;
  bool radial_, extend0_, extend1_;
};

}  // namespace vellum::render::detail
