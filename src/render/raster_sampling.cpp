#include "raster_sampling.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#include "../codec/area_sampling.hpp"

namespace vellum::render::detail {
namespace {

float hard_light(float b, float s) {
  return s <= 0.5F ? 2 * s * b : 1 - 2 * (1 - s) * (1 - b);
}

// PDF separable blend functions operate on straight color components.
float channel(float b, float s, BlendMode mode) {
  switch (mode) {
    case BlendMode::Multiply:
      return b * s;
    case BlendMode::Screen:
      return b + s - b * s;
    case BlendMode::Overlay:
      return hard_light(s, b);
    case BlendMode::Darken:
      return std::min(b, s);
    case BlendMode::Lighten:
      return std::max(b, s);
    case BlendMode::ColorDodge:
      return b == 0 ? 0 : s == 1 ? 1 : std::min(1.F, b / (1 - s));
    case BlendMode::ColorBurn:
      return b == 1 ? 1 : s == 0 ? 0 : 1 - std::min(1.F, (1 - b) / s);
    case BlendMode::HardLight:
      return hard_light(b, s);
    case BlendMode::SoftLight: {
      if (s <= 0.5F) {
        return b - (1 - 2 * s) * b * (1 - b);
      }
      const auto d = b <= 0.25F ? ((16 * b - 12) * b + 4) * b : std::sqrt(b);
      return b + (2 * s - 1) * (d - b);
    }
    case BlendMode::Difference:
      return std::abs(b - s);
    case BlendMode::Exclusion:
      return b + s - 2 * b * s;
    default:
      return s;
  }
}

// ISO 32000-1, 11.3.5.3. SetSat maps the whole interval [min, max]
// to [0, sat], preserving the middle component's position and ties.
float saturation(RgbaColor c) {
  return std::max({c.r, c.g, c.b}) - std::min({c.r, c.g, c.b});
}

RgbaColor set_sat(RgbaColor c, float sat) {
  const auto low = std::min({c.r, c.g, c.b});
  const auto span = saturation(c);
  if (span == 0) {
    return {};
  }
  const auto map = [&](float x) { return (x - low) / span * sat; };
  return {map(c.r), map(c.g), map(c.b)};
}

RgbaColor set_lum(RgbaColor c, float lum) {
  // ClipColor scales all deviations from the target luminosity together.
  // The channel span is at most one, so only one end can be out of gamut.
  const auto shift = lum - luminosity(c);
  const auto low = std::min({c.r, c.g, c.b}) + shift;
  const auto high = std::max({c.r, c.g, c.b}) + shift;
  float scale = 1;
  if (low < 0) {
    scale = lum / (lum - low);
  } else if (high > 1) {
    scale = (1 - lum) / (high - lum);
  }
  const auto clip = [&](float x) { return lum + (x + shift - lum) * scale; };
  return {clip(c.r), clip(c.g), clip(c.b)};
}

RgbaColor blend_color(RgbaColor b, RgbaColor s, BlendMode mode) {
  switch (mode) {
    case BlendMode::Hue:
      return set_lum(set_sat(s, saturation(b)), luminosity(b));
    case BlendMode::Saturation:
      return set_lum(set_sat(b, saturation(s)), luminosity(b));
    case BlendMode::Color:
      return set_lum(s, luminosity(b));
    case BlendMode::Luminosity:
      return set_lum(b, luminosity(s));
    default:
      return {channel(b.r, s.r, mode), channel(b.g, s.g, mode), channel(b.b, s.b, mode)};
  }
}

}  // namespace

Pixel blend(Pixel source, Pixel backdrop, BlendMode mode) {
  if (backdrop.a == 0 || source.a == 0 || mode == BlendMode::Normal) {
    return source;
  }
  const auto s = source.straight();
  const auto color = blend_color(backdrop.straight(), s, mode);
  // Only the overlapping fraction of the source sees the blend function.
  const auto mix = [&](float cs, float blended) {
    return source.a * std::lerp(cs, blended, backdrop.a);
  };
  return {mix(s.r, color.r), mix(s.g, color.g), mix(s.b, color.b), source.a};
}

Result<void> ImageSampler::prepare(const Matrix3x2& inv, double scale, Rect window,
                                   std::size_t& remaining) {
  // Length of each source coordinate's gradient in texels per device pixel.
  const double step_x = std::hypot(inv.a, inv.c) * width_ / scale;
  const double step_y = std::hypot(inv.b, inv.d) * height_ / scale;
  if (std::max(step_x, step_y) <= 1.25) {
    return {};
  }
  interpolate_ = true;
  const auto dimension = [](std::uint32_t size, double step) {
    return static_cast<std::uint32_t>(std::max(1., std::round(size / std::max(1., step))));
  };
  width_ = dimension(width_, step_x);
  height_ = dimension(height_, step_y);
  if (width_ == source_.width && height_ == source_.height) {
    return {};
  }

  const auto uv = inv.transform_rect(window);
  const auto boundary = [](double value, std::uint32_t n, bool upper) {
    if (!std::isfinite(value)) {
      return upper ? n : 0U;
    }
    const auto p = std::clamp(value, 0., 1.) * n;
    return static_cast<std::uint32_t>(upper ? std::min<double>(n, std::ceil(p) + 1)
                                            : std::max(0., std::floor(p) - 1));
  };
  left_ = boundary(uv.x0, width_, false);
  top_ = boundary(uv.y0, height_, false);
  const auto right = boundary(uv.x1, width_, true);
  const auto bottom = boundary(uv.y1, height_, true);
  level_.width = right - left_;
  level_.height = bottom - top_;
  // Both dimensions are bounded by the validated source dimensions.
  const auto bytes = static_cast<std::size_t>(level_.width) * level_.height * 4;
  if (bytes > remaining || level_.width > (remaining - bytes) / sizeof(codec::detail::AreaSum)) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Image filter memory limit exceeded"};
  }
  // Only the level persists. Scratch holds the current output row and is
  // released before the next sampler can spend the rest of the budget.
  remaining -= bytes;
  level_.rgba.resize(bytes);
  codec::detail::area_sample<4>(source_.rgba.data(), source_.width, source_.height,
                                level_.rgba.data(), width_, height_, left_, top_, right, bottom);
  return {};
}

namespace {

Pixel texel(const std::uint8_t* p) {
  const float a = p[3] / 255.F;
  return {p[0] / 255.F * a, p[1] / 255.F * a, p[2] / 255.F * a, a};
}

}  // namespace

void ImageSampler::columns(std::span<Column> out, std::uint32_t left, const Matrix3x2& inverse,
                           double scale) const {
  const auto& image = level_.rgba.empty() ? source_ : level_;
  // Anchor stepping to the global pixel grid. A tile starting partway
  // through a block must round just like the corresponding full-page row.
  const auto du = inverse.a / scale;
  auto x = left & ~31U;
  double u = 0;
  while (!out.empty()) {
    if ((x & 31U) == 0) {
      u = inverse.a * ((x + .5) / scale) + inverse.e;
    }
    if (x >= left) {
      if (interpolate_) {
        const auto pos = std::clamp(u * width_ - .5 - left_, 0., image.width - 1.);
        const auto a = static_cast<std::uint32_t>(pos);
        out.front() = {a, std::min(a + 1, image.width - 1), static_cast<float>(pos - a)};
      } else {
        // Re-evaluate near an exact texel boundary instead of letting
        // accumulated roundoff change the nearest-neighbor decision.
        auto pos = u * image.width;
        if (std::abs(pos - std::round(pos)) < 1e-7) {
          pos = (inverse.a * ((x + .5) / scale) + inverse.e) * image.width;
        }
        const auto a = static_cast<std::uint32_t>(std::clamp(pos, 0., image.width - 1.));
        out.front() = {a, a, 0};
      }
      out = out.subspan(1);
    }
    ++x;
    u += du;
  }
}

void ImageSampler::sample_row(std::span<Pixel> out, std::span<const Column> columns,
                              double v) const {
  const auto& image = level_.rgba.empty() ? source_ : level_;
  const auto stride = static_cast<std::size_t>(image.width) * 4;
  if (!interpolate_) {
    const auto y = static_cast<std::uint32_t>(std::clamp(v * image.height, 0., image.height - 1.));
    const auto* row = image.rgba.data() + y * stride;
    for (std::size_t i = 0; i < out.size(); ++i) {
      out[i] = texel(row + 4ULL * columns[i].first);
    }
    return;
  }
  const auto y = std::clamp(v * height_ - .5 - top_, 0., image.height - 1.);
  const auto y0 = static_cast<std::uint32_t>(y);
  const auto fy = static_cast<float>(y - y0);
  const auto* row0 = image.rgba.data() + y0 * stride;
  const auto* row1 = y0 + 1 < image.height ? row0 + stride : row0;
  for (std::size_t i = 0; i < out.size(); ++i) {
    const auto [x0, x1, fx] = columns[i];
    const auto* a = row0 + 4ULL * x0;
    const auto* b = row0 + 4ULL * x1;
    const auto* c = row1 + 4ULL * x0;
    const auto* d = row1 + 4ULL * x1;
    if (std::memcmp(a, b, 4) == 0 && std::memcmp(a, c, 4) == 0 && std::memcmp(a, d, 4) == 0) {
      out[i] = texel(a);
    } else {
      out[i] = (texel(a) * (1 - fx) + texel(b) * fx) * (1 - fy) +
               (texel(c) * (1 - fx) + texel(d) * fx) * fy;
    }
  }
}

Pixel ImageSampler::sample(Point uv) const {
  const auto& image = level_.rgba.empty() ? source_ : level_;
  const auto data = [&](std::size_t x, std::size_t y) {
    return image.rgba.data() + 4 * (y * image.width + x);
  };
  if (image.width == 1 && image.height == 1) {
    return texel(data(0, 0));
  }
  if (!interpolate_) {
    const auto index = [](double u, std::uint32_t size) {
      return static_cast<std::size_t>(std::clamp(u * size, 0., size - 1.));
    };
    return texel(data(index(uv.x, image.width), index(uv.y, image.height)));
  }
  // Apply the half-texel shift before clamping. Filtering premultiplied
  // channels keeps RGB from transparent texels out of visible edges.
  const auto x = std::clamp(uv.x * width_ - 0.5 - left_, 0., image.width - 1.);
  const auto y = std::clamp(uv.y * height_ - 0.5 - top_, 0., image.height - 1.);
  const auto x0 = static_cast<std::uint32_t>(x), y0 = static_cast<std::uint32_t>(y);
  const auto x1 = std::min(x0 + 1, image.width - 1), y1 = std::min(y0 + 1, image.height - 1);
  const auto* a = data(x0, y0);
  const auto* b = data(x1, y0);
  const auto* c = data(x0, y1);
  const auto* d = data(x1, y1);
  // Large flat fills are common in diagrams. Interpolation is constant
  // across such a cell, including when its texels are partially transparent.
  if (std::memcmp(a, b, 4) == 0 && std::memcmp(a, c, 4) == 0 && std::memcmp(a, d, 4) == 0) {
    return texel(a);
  }
  const auto fx = static_cast<float>(x - x0), fy = static_cast<float>(y - y0);
  return (texel(a) * (1 - fx) + texel(b) * fx) * (1 - fy) +
         (texel(c) * (1 - fx) + texel(d) * fx) * fy;
}

Gradient::Gradient(const AxialShading& s)
    : stops_(s.stops),
      start_(s.p0),
      delta_{s.p1.x - s.p0.x, s.p1.y - s.p0.y},
      radius_(0),
      dr_(0),
      coefficient_(delta_.x * delta_.x + delta_.y * delta_.y),
      radial_(false),
      extend0_(s.extend0),
      extend1_(s.extend1) {}

Gradient::Gradient(const RadialShading& s)
    : stops_(s.stops),
      start_(s.c0),
      delta_{s.c1.x - s.c0.x, s.c1.y - s.c0.y},
      radius_(s.r0),
      dr_(s.r1 - s.r0),
      coefficient_(delta_.x * delta_.x + delta_.y * delta_.y - dr_ * dr_),
      radial_(true),
      extend0_(s.extend0),
      extend1_(s.extend1) {}

bool Gradient::valid() const {
  return std::isfinite(coefficient_) && radius_ >= 0 && radius_ + dr_ >= 0 && !stops_.empty() &&
         std::ranges::all_of(stops_,
                             [](const auto& s) { return s.offset >= 0 && s.offset <= 1; }) &&
         std::ranges::is_sorted(stops_, {}, &GradientStop::offset);
}

bool Gradient::intersects(Rect bounds) const {
  if (radial_) {
    if (extend0_ || extend1_) {
      return true;
    }
    // The union of the interpolated circles is contained in the
    // bounding rectangle of the endpoint circles.
    const double r = radius_ + dr_;
    const double x = start_.x + delta_.x, y = start_.y + delta_.y;
    return bounds.x1 >= std::min(start_.x - radius_, x - r) &&
           bounds.x0 <= std::max(start_.x + radius_, x + r) &&
           bounds.y1 >= std::min(start_.y - radius_, y - r) &&
           bounds.y0 <= std::max(start_.y + radius_, y + r);
  }
  // Axial gradients are infinite perpendicular to their axis. Reject
  // only if all four corners project beyond a non-extended endpoint.
  const auto project = [&](double x, double y) {
    return (x - start_.x) * delta_.x + (y - start_.y) * delta_.y;
  };
  const double lo =
      project(delta_.x < 0 ? bounds.x1 : bounds.x0, delta_.y < 0 ? bounds.y1 : bounds.y0);
  const double hi =
      project(delta_.x < 0 ? bounds.x0 : bounds.x1, delta_.y < 0 ? bounds.y0 : bounds.y1);
  constexpr double epsilon = 8 * std::numeric_limits<double>::epsilon();
  return (extend0_ || hi >= -epsilon * coefficient_) &&
         (extend1_ || lo <= (1 + epsilon) * coefficient_);
}

std::optional<double> Gradient::parameter(Point p) const {
  const double x = p.x - start_.x, y = p.y - start_.y;
  const double dot = x * delta_.x + y * delta_.y;
  // An inverse transform or root calculation can move an exact endpoint
  // a few ulps outside the closed interval. Preserve the endpoint color.
  constexpr double epsilon = 8 * std::numeric_limits<double>::epsilon();
  const auto domain = [&](double t) -> std::optional<double> {
    if (!std::isfinite(t) || (!extend0_ && t < -epsilon) || (!extend1_ && t > 1 + epsilon)) {
      return {};
    }
    return std::clamp(t, 0., 1.);
  };
  if (!radial_) {
    return coefficient_ == 0 ? std::nullopt : domain(dot / coefficient_);
  }
  if (delta_.x == 0 && delta_.y == 0) {
    // Avoid cancellation at the common center, including extended cones.
    return dr_ == 0 ? std::nullopt : domain((std::hypot(x, y) - radius_) / dr_);
  }

  // |p - (c0 + t * delta)|² = (r0 + t * dr)². Of the circles
  // covering p, PDF paints the one with the greatest admissible t last.
  const double a = coefficient_, b = dot + radius_ * dr_;
  const double c = x * x + y * y - radius_ * radius_;
  const auto circle = [&](double t) -> std::optional<double> {
    // Extrapolate only until the radius reaches zero. Negative radii
    // also solve the squared equation but belong to the opposite cone.
    return radius_ + t * dr_ < -epsilon * radius_ ? std::nullopt : domain(t);
  };
  if (a == 0) {
    if (b != 0) {
      return circle(c / (2 * b));
    }
    if (c == 0 && dr_ != 0) {
      return 1.;
    }
    return {};
  }
  const double discriminant = b * b - a * c;
  if (discriminant >= -epsilon * b * b) {
    // Use the product of the roots to avoid cancellation near t = 0.
    const double q = b + std::copysign(std::sqrt(std::max(0., discriminant)), b);
    double t0 = q / a, t1 = q == 0 ? t0 : c / q;
    if (t0 > t1) {
      std::swap(t0, t1);
    }
    if (auto last = circle(t1)) {
      return last;
    }
    return circle(t0);
  }
  return {};
}

std::optional<Pixel> Gradient::sample(Point p) const {
  auto t = parameter(p);
  if (!t) {
    return {};
  }
  if (*t < stops_.front().offset) {
    return Pixel::from(stops_.front().color);
  }
  if (*t >= stops_.back().offset) {
    return Pixel::from(stops_.back().color);
  }
  const auto hi = stops_.size() == 2
                      ? stops_.begin() + 1
                      : std::ranges::upper_bound(stops_, *t, {}, &GradientStop::offset);
  const auto lo = hi - 1;
  const auto u = static_cast<float>((*t - lo->offset) / (hi->offset - lo->offset));
  const auto& a = lo->color;
  const auto& b = hi->color;
  return Pixel::from({std::lerp(a.r, b.r, u), std::lerp(a.g, b.g, u), std::lerp(a.b, b.b, u),
                      std::lerp(a.a, b.a, u)});
}

}  // namespace vellum::render::detail
