#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "jbig2_entropy.hpp"

namespace vellum::codec::jbig2 {

using Coordinate = std::int64_t;

inline void require(bool ok, const char* message) {
  if (!ok) {
    throw Error{ErrorCode::CodecError, 0, message};
  }
}

// A bounded arithmetic segment includes its termination marker. Without it
// even a truncated interval can supply enough decisions for a small region.
inline Bytes arithmetic_data(Bytes input) {
  require(input.size() >= 2 && input[input.size() - 2] == std::byte{0xff} &&
              input.back() == std::byte{0xac},
          "Missing JBIG2 arithmetic terminator");
  return input;
}

inline void check_limit(bool ok, const char* message) {
  if (!ok) {
    throw Error{ErrorCode::DecompressionLimitExceeded, 0, message};
  }
}

// Limit aggregate bitmap storage, including temporary and intermediate planes,
// independently of the PDF output ceiling. Repeated draws also cost work even
// when they do not allocate any additional bitmap data.
struct Budget {
  explicit Budget(const SecurityLimits& limits);

  std::size_t bytes;
  std::uint64_t work;
  std::size_t elements;
  std::size_t instances;

  void charge(std::size_t count, std::size_t size = 1);
  void draw(Coordinate width, Coordinate height);
  void objects(std::size_t count);
};

struct Bitmap {
  Coordinate width = 0, height = 0;
  std::vector<std::byte> data;

  Bitmap() = default;
  Bitmap(Budget& budget, Coordinate w, Coordinate h, bool ink = false);
  void grow(Budget& budget, Coordinate h, bool ink);
  std::size_t stride() const { return static_cast<std::size_t>((width + 7) / 8); }

  unsigned pixel(Coordinate x, Coordinate y) const {
    if (x < 0 || y < 0 || x >= width || y >= height) {
      return 0;
    }
    const auto value =
        data[static_cast<std::size_t>(y) * stride() + static_cast<std::size_t>(x / 8)];
    return std::to_integer<unsigned>(value >> (7 - (x & 7))) & 1U;
  }

  void set(Coordinate x, Coordinate y, unsigned ink) {
    auto& value = data[static_cast<std::size_t>(y) * stride() + static_cast<std::size_t>(x / 8)];
    const auto mask = std::byte{0x80} >> (x & 7);
    value = ink ? value | mask : value & ~mask;
  }

  void combine(Budget& budget, const Bitmap& source, Coordinate dx, Coordinate dy, unsigned op);
  Bitmap crop(Budget& budget, Coordinate x, Coordinate y, Coordinate w, Coordinate h) const;
  void mmr(Reader& reader, bool plane = false);
};

struct Offset {
  int x = 0, y = 0;
  bool operator==(const Offset&) const = default;
};

struct Template {
  unsigned index = 0;
  bool typical = false;
  std::array<Offset, 4> at{{{3, -1}, {-3, -1}, {2, -2}, {-2, -2}}};
  void read_at(Reader& in, bool refinement = false);
};

using Contexts = std::vector<Context>;

void generic(Bitmap& out, const Template& coding, MQ& mq, Contexts& stats,
             const Bitmap* skip = nullptr);
void refine(Bitmap& out, const Template& coding, MQ& mq, Contexts& stats, const Bitmap& ref,
            Coordinate dx = 0, Coordinate dy = 0);

}  // namespace vellum::codec::jbig2
