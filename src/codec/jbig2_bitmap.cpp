#include "jbig2_bitmap.hpp"

#include <algorithm>

#include "ccitt_mmr.hpp"

namespace vellum::codec::jbig2 {

Budget::Budget(const SecurityLimits& limits)
    : bytes(limits.max_decompressed_bytes),
      work(std::min<std::uint64_t>(bytes, UINT32_MAX) * 32),
      elements(std::min(limits.max_object_count, limits.max_container_elements)),
      instances(std::min(limits.max_content_ops, static_cast<std::size_t>(UINT32_MAX))) {}

void Budget::charge(std::size_t count, std::size_t size) {
  check_limit(!size || count <= bytes / size, "JBIG2 buffer budget exceeded");
  bytes -= count * size;
}

void Budget::objects(std::size_t count) {
  check_limit(count <= elements, "JBIG2 dictionary or reference limit exceeded");
  elements -= count;
}

void Budget::draw(Coordinate width, Coordinate height) {
  const auto pixels = static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
  check_limit(pixels <= work, "JBIG2 pixel work limit exceeded");
  work -= pixels;
}

Bitmap::Bitmap(Budget& budget, Coordinate w, Coordinate h, bool ink) : width(w) {
  require(w > 0 && h > 0, "Empty JBIG2 bitmap");
  grow(budget, h, ink);
}

void Bitmap::grow(Budget& budget, Coordinate h, bool ink) {
  // Bound each axis as well as the product. Keep all clip arithmetic signed.
  constexpr Coordinate max_axis = 1 << 24;
  check_limit(width > 0 && width <= max_axis && h <= max_axis, "JBIG2 dimensions too large");
  if (h <= height) {
    return;
  }
  budget.charge(static_cast<std::size_t>(h - height), stride());
  budget.draw(width, h - height);
  data.resize(static_cast<std::size_t>(h) * stride(), ink ? std::byte{255} : std::byte{0});
  height = h;
}

void Bitmap::combine(Budget& budget, const Bitmap& source, Coordinate dx, Coordinate dy,
                     unsigned op) {
  require(op <= 4, "Invalid JBIG2 combination operator");
  const auto x0 = std::max<Coordinate>(0, dx), y0 = std::max<Coordinate>(0, dy);
  const auto x1 = std::min(width, dx + source.width), y1 = std::min(height, dy + source.height);
  if (x0 >= x1 || y0 >= y1) {
    return;
  }
  budget.draw(x1 - x0, y1 - y0);
  const auto merge = [op](auto a, auto b) {
    switch (op) {
      case 0:
        return a | b;
      case 1:
        return a & b;
      case 2:
        return a ^ b;
      case 3:
        return ~(a ^ b);
      default:
        return b;
    }
  };
  // Scanned pages usually consist of one full-width generic region.
  // Combine packed rows directly when the two row boundaries coincide.
  if (dx == 0 && width == source.width && width % 8 == 0) {
    auto* dst = data.data() + static_cast<std::size_t>(y0) * stride();
    const auto* src = source.data.data() + static_cast<std::size_t>(y0 - dy) * stride();
    const auto count = static_cast<std::size_t>(y1 - y0) * stride();
    std::transform(dst, dst + count, src, dst, merge);
    return;
  }
  for (auto y = y0; y < y1; ++y) {
    for (auto x = x0; x < x1; ++x) {
      set(x, y, merge(pixel(x, y), source.pixel(x - dx, y - dy)) & 1U);
    }
  }
}

Bitmap Bitmap::crop(Budget& budget, Coordinate x, Coordinate y, Coordinate w, Coordinate h) const {
  Bitmap result(budget, w, h);
  result.combine(budget, *this, -x, -y, 4);
  return result;
}

void Bitmap::mmr(Reader& reader, bool plane) {
  const auto result =
      detail::decode_mmr(reader.rest(), static_cast<std::size_t>(width), data, plane);
  if (!result) {
    throw result.error();
  }
  reader.take(plane ? result.value() : reader.remaining());
}

void Template::read_at(Reader& in, bool refinement) {
  const unsigned count = refinement ? (index ? 0U : 2U) : (index ? 1U : 4U);
  for (unsigned i = 0; i < count; ++i) {
    at[i] = {in.i8(), in.i8()};
    require((refinement && i == 1) || at[i].y < 0 || (at[i].y == 0 && at[i].x < 0),
            "Non-causal JBIG2 adaptive pixel");
  }
}

namespace {

// T.88 figure 3. At the start of each byte, keep previous/current/next
// bytes of both reference rows in two registers. The two context windows
// span x-2..x+2 and x-3..x+3 respectively, with zero extension at all edges.
void nominal_row(Bitmap& out, Coordinate y, MQ& mq, Context* stats) {
  const auto stride = out.stride();
  auto* row_y0 = out.data.data() + static_cast<std::size_t>(y) * stride;
  const auto* row_y1 = y > 0 ? row_y0 - stride : nullptr;
  const auto* row_y2 = y > 1 ? row_y1 - stride : nullptr;
  unsigned far = row_y2 ? std::to_integer<unsigned>(row_y2[0]) : 0;
  unsigned near = row_y1 ? std::to_integer<unsigned>(row_y1[0]) : 0;
  unsigned left = 0;
  for (std::size_t i = 0; i < stride; ++i) {
    far <<= 8;
    near <<= 8;
    if (i + 1 < stride) {
      if (row_y2) {
        far |= std::to_integer<unsigned>(row_y2[i + 1]);
      }
      if (row_y1) {
        near |= std::to_integer<unsigned>(row_y1[i + 1]);
      }
    }
    const unsigned count =
        std::min(8U, static_cast<unsigned>(out.width) - 8U * static_cast<unsigned>(i));
    // Test all the reference bits used by the next eight positions together.
    if (count == 8 && !(left | (far & 0x3ffc0U) | (near & 0x7ffe0U)) && mq.zero_byte(stats[0])) {
      row_y0[i] = std::byte{0};
      continue;
    }
    for (unsigned bit = 0; bit < count; ++bit) {
      const unsigned ctx =
          (((far << bit) >> 2) & 0xf800U) | (((near << bit) >> 8) & 0x07f0U) | (left & 15U);
      left = (left << 1) | mq.bit(stats[ctx]);
    }
    row_y0[i] = static_cast<std::byte>(left << (8U - count));
    left &= 15U;
  }
}

// T.88 figures 3-6. Each row register slides one pixel at a time, so the
// nominal template needs only two reads and the last decoded bit. Insert
// displaced adaptive pixels into their nominal slots *after* sliding.
template <unsigned Index>
void generic_rows(Bitmap& out, const Template& coding, MQ& mq, Contexts& stats,
                  const Bitmap* skip) {
  struct Layout {
    unsigned far, near, left;
    int far_right, near_right;
    unsigned sltp;
  };
  constexpr Layout layouts[] = {{5, 7, 4, 2, 3, 0x9b25},
                                {4, 6, 3, 2, 3, 0x795},
                                {3, 5, 2, 1, 2, 0xe5},
                                {0, 6, 4, 0, 2, 0x195}};
  constexpr auto layout = layouts[Index];
  stats.resize(1U << (layout.far + layout.near + layout.left));
  constexpr std::array<Offset, 4> nominal{{{layout.near_right, -1}, {-3, -1}, {2, -2}, {-2, -2}}};
  constexpr unsigned positions[] = {layout.left, 10, 11, 15};
  const bool custom = coding.at != nominal;
  bool typical = false;
  for (Coordinate y = 0; y < out.height; ++y) {
    if (coding.typical) {
      typical ^= mq.bit(stats[layout.sltp]) != 0;
    }
    if (typical) {
      if (y != 0) {
        const auto start = static_cast<std::size_t>(y) * out.stride();
        std::copy_n(out.data.data() + start - out.stride(), out.stride(), out.data.data() + start);
      }
      continue;
    }
    if constexpr (Index == 0) {
      if (!custom && !skip) {
        nominal_row(out, y, mq, stats.data());
        continue;
      }
    }
    unsigned far = 0, near = 0, left = 0;
    for (Coordinate x = -layout.near_right; x < out.width; ++x) {
      if constexpr (layout.far != 0) {
        far = ((far << 1) | out.pixel(x + layout.far_right, y - 2)) & ((1U << layout.far) - 1);
      }
      near = ((near << 1) | out.pixel(x + layout.near_right, y - 1)) & ((1U << layout.near) - 1);
      if (x < 0) {
        continue;
      }
      unsigned ctx = (((far << layout.near) | near) << layout.left) | left;
      if (custom) {
        for (unsigned i = 0; i < (Index ? 1U : 4U); ++i) {
          const auto [ax, ay] = coding.at[i];
          const auto pos = positions[i];
          ctx = (ctx & ~(1U << pos)) | (out.pixel(x + ax, y + ay) << pos);
        }
      }
      const unsigned value = skip && skip->pixel(x, y) ? 0U : mq.bit(stats[ctx]);
      if (value) {
        out.set(x, y, 1);
      }
      left = ((left << 1) | value) & ((1U << layout.left) - 1);
    }
  }
}
}  // namespace

void generic(Bitmap& out, const Template& coding, MQ& mq, Contexts& stats, const Bitmap* skip) {
  switch (coding.index) {
    case 0:
      return generic_rows<0>(out, coding, mq, stats, skip);
    case 1:
      return generic_rows<1>(out, coding, mq, stats, skip);
    case 2:
      return generic_rows<2>(out, coding, mq, stats, skip);
    case 3:
      return generic_rows<3>(out, coding, mq, stats, skip);
  }
}

void refine(Bitmap& out, const Template& coding, MQ& mq, Contexts& stats, const Bitmap& ref,
            Coordinate dx, Coordinate dy) {
  // Figures 12-16. Read refined pixels first, then reference pixels in
  // raster order. SLTP reuses the context with only the reference centre set.
  const bool small = coding.index != 0;
  stats.resize(small ? 1024 : 8192);
  bool typical = false;
  for (Coordinate y = 0; y < out.height; ++y) {
    if (coding.typical) {
      typical ^= mq.bit(stats[small ? 8 : 16]) != 0;
    }
    for (Coordinate x = 0; x < out.width; ++x) {
      const auto rx = x - dx, ry = y - dy;
      if (typical) {
        const auto center = ref.pixel(rx, ry);
        bool uniform = true;
        for (int j = -1; j <= 1 && uniform; ++j) {
          for (int i = -1; i <= 1; ++i) {
            if (ref.pixel(rx + i, ry + j) != center) {
              uniform = false;
              break;
            }
          }
        }
        if (uniform) {
          out.set(x, y, center);
          continue;
        }
      }
      unsigned ctx =
          small ? out.pixel(x - 1, y - 1) : out.pixel(x + coding.at[0].x, y + coding.at[0].y);
      auto add = [&](unsigned bit) { ctx = (ctx << 1) | bit; };
      add(out.pixel(x, y - 1));
      add(out.pixel(x + 1, y - 1));
      add(out.pixel(x - 1, y));
      if (!small) {
        add(ref.pixel(rx + coding.at[1].x, ry + coding.at[1].y));
      }
      add(ref.pixel(rx, ry - 1));
      if (!small) {
        add(ref.pixel(rx + 1, ry - 1));
      }
      for (int i = -1; i <= 1; ++i) {
        add(ref.pixel(rx + i, ry));
      }
      if (!small) {
        add(ref.pixel(rx - 1, ry + 1));
      }
      add(ref.pixel(rx, ry + 1));
      add(ref.pixel(rx + 1, ry + 1));
      out.set(x, y, mq.bit(stats[ctx]));
    }
  }
}

}  // namespace vellum::codec::jbig2
