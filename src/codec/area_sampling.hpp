#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace vellum::codec::detail {

// Keep the exact, unnormalized premultiplied sums through both passes. The
// largest channel is bounded by 255 * 255 * source.width * source.height.
struct AreaSum {
  std::uint64_t r = 0, g = 0, b = 0, a = 0;

  void add(const std::uint8_t* p, std::uint64_t dx) {
    const auto weight = dx * p[3];
    r += p[0] * weight;
    g += p[1] * weight;
    b += p[2] * weight;
    a += weight;
  }

  void accumulate(const AreaSum& row, std::uint64_t dy) {
    r += row.r * dy;
    g += row.g * dy;
    b += row.b * dy;
    a += row.a * dy;
  }

  void write(std::uint8_t* dst, std::uint64_t area, std::uint64_t reciprocal) const {
    if (a == 255 * area && reciprocal != 0) {
      // All opaque bins share a denominator. For n < 2^48, multiplying
      // by floor(2^48 / a) underestimates n / a by less than one. The
      // remainder check keeps half-way cases identical to integer division.
      const auto channel = [&](std::uint64_t sum) {
        const auto n = sum + a / 2;
        const auto q = (n * reciprocal) >> 48;
        return static_cast<std::uint8_t>(q + (n - q * a >= a));
      };
      dst[0] = channel(r);
      dst[1] = channel(g);
      dst[2] = channel(b);
      dst[3] = 255;
      return;
    }
    if (a) {
      dst[0] = static_cast<std::uint8_t>((r + a / 2) / a);
      dst[1] = static_cast<std::uint8_t>((g + a / 2) / a);
      dst[2] = static_cast<std::uint8_t>((b + a / 2) / a);
      dst[3] = static_cast<std::uint8_t>((a + area / 2) / area);
    }
  }
};

// The optimizer can stream gray, RGB or CMYK samples directly. Avoid
// materializing a second copy of the source just to add an opaque alpha byte.
template <unsigned Channels>
struct OpaqueSum {
  std::array<std::uint64_t, Channels> values{};

  void add(const std::uint8_t* p, std::uint64_t dx) {
    for (unsigned k = 0; k < Channels; ++k) {
      values[k] += p[k] * dx;
    }
  }

  void accumulate(const OpaqueSum& row, std::uint64_t dy) {
    for (unsigned k = 0; k < Channels; ++k) {
      values[k] += row.values[k] * dy;
    }
  }

  void write(std::uint8_t* dst, std::uint64_t area, std::uint64_t) const {
    for (unsigned k = 0; k < Channels; ++k) {
      dst[k] = static_cast<std::uint8_t>((values[k] + area / 2) / area);
    }
  }
};

// Exact area integration shared by ImageSampler and the optimizer. Dimensions
// must be positive, validated and no larger than the corresponding source
// dimension. The output rectangle [left,right) x [top,bottom) is tightly packed.
template <unsigned Channels, bool Alpha = Channels == 4>
void area_sample(const std::uint8_t* src, std::uint64_t src_w, std::uint64_t src_h,
                 std::uint8_t* dst, std::uint32_t width, std::uint32_t height, std::uint32_t left,
                 std::uint32_t top, std::uint32_t right, std::uint32_t bottom) {
  static_assert(Channels == 1 || Channels == 3 || Channels == 4);
  static_assert(!Alpha || Channels == 4);
  using Sum = std::conditional_t<Alpha, AreaSum, OpaqueSum<Channels>>;
  std::vector<Sum> row(right - left);

  // Each output bin is src_w by src_h grid units, each input texel is
  // width by height. Start at the exact fractional edge of a cropped bin.
  const auto area = src_w * src_h;
  // The rounded numerator is at most 255.5 * 255 * area.
  const auto reciprocal = area <= (1ULL << 32) ? (1ULL << 48) / (255 * area) : 0;
  const auto first = left * src_w / width;
  const auto first_dx = width - left * src_w % width;
  auto dy = height - top * src_h % height;
  auto pending_y = src_h;
  for (auto y = top * src_h / height; y * height < bottom * src_h; ++y) {
    const auto* p = src + Channels * (y * src_w + first);
    auto dx = first_dx;
    for (auto& sum : row) {
      Sum horizontal;
      auto pending_x = src_w;
      while (dx <= pending_x) {
        horizontal.add(p, dx);
        pending_x -= dx;
        p += Channels;
        dx = width;
      }
      if (pending_x) {
        horizontal.add(p, pending_x);
        dx -= pending_x;
      }
      // Split a boundary row without rescanning it. A source row can touch
      // at most two output rows because this level never upsamples.
      sum.accumulate(horizontal, std::min(dy, pending_y));
      if (dy >= pending_y) {
        sum.write(dst, area, reciprocal);
        dst += Channels;
        sum = {};
        sum.accumulate(horizontal, dy - pending_y);
      }
    }
    pending_y = (dy >= pending_y ? src_h : 0) + pending_y - dy;
    dy = height;
  }
}

}  // namespace vellum::codec::detail
