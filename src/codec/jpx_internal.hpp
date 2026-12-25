#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory_resource>
#include <span>
#include <vector>

#include "vellum/codec/codec.hpp"

namespace vellum::codec::jpx {

using Bytes = std::span<const std::byte>;
using Coord = std::uint64_t;
template <class T>
using List = std::pmr::vector<T>;

inline void require(bool ok, const char* message) {
  if (!ok)
    throw Error{ErrorCode::CodecError, 0, message};
}

inline void limit(bool ok, const char* message) {
  if (!ok)
    throw Error{ErrorCode::DecompressionLimitExceeded, 0, message};
}

// One allocator for all variable-sized scratch data, including simultaneous
// old and new storage while a packet or segment vector grows.
class Workspace final : public std::pmr::memory_resource {
public:
  explicit Workspace(const SecurityLimits& bounds)
      : limits(bounds), left_(bounds.max_jpx_work_bytes) {}
  const SecurityLimits& limits;
  void count(std::size_t n) const {
    if (n > limits.max_container_elements)
      throw Error{ErrorCode::ContainerLimitExceeded, 0, "Too many JPEG 2000 elements"};
  }

private:
  void* do_allocate(std::size_t n, std::size_t align) override {
    limit(n <= left_, "JPEG 2000 workspace limit");
    left_ -= n;
    return std::pmr::new_delete_resource()->allocate(n, align);
  }
  void do_deallocate(void* p, std::size_t n, std::size_t align) override {
    std::pmr::new_delete_resource()->deallocate(p, n, align);
    left_ += n;
  }
  bool do_is_equal(const memory_resource& other) const noexcept override { return this == &other; }
  std::size_t left_;
};

struct Reader {
  Bytes data;
  Bytes take(std::size_t n) {
    require(n <= data.size(), "Truncated JPEG 2000 stream");
    const auto result = data.first(n);
    data = data.subspan(n);
    return result;
  }
  unsigned u8() { return std::to_integer<unsigned>(take(1).front()); }
  unsigned u16() {
    const unsigned hi = u8();
    return hi * 256 + u8();
  }
  unsigned u32() {
    const unsigned hi = u16();
    return (hi << 16) | u16();
  }
  unsigned marker() {
    require(u8() == 255, "Expected JPEG 2000 marker");
    unsigned code = u8();
    while (code == 255) code = u8();
    return code;
  }
  Reader segment() {
    const auto n = u16();
    require(n >= 2, "Invalid JPEG 2000 marker length");
    return {take(n - 2)};
  }
};

inline Coord ceil_div(Coord x, Coord y) {
  return (x + y - 1) / y;
}

struct Rect {
  Coord x0, y0, x1, y1;
  unsigned width() const { return static_cast<unsigned>(x1 - x0); }
  unsigned height() const { return static_cast<unsigned>(y1 - y0); }
  Rect reduced(Coord dx, Coord dy) const {
    return {ceil_div(x0, dx), ceil_div(y0, dy), ceil_div(x1, dx), ceil_div(y1, dy)};
  }
};

struct Component {
  unsigned depth, dx, dy;
  bool is_signed;
};
struct Grid {
  Rect image;
  Coord tx, ty, tw, th;
  unsigned columns, tiles, count;
  std::array<Component, 4> components;
};

struct Coding {
  unsigned levels = 0, cbx = 0, cby = 0, style = 0;
  bool reversible = false;
  std::array<unsigned, 33> precincts{};
};
struct Quantization {
  unsigned type = 0, guard = 0, count = 0;
  std::array<unsigned, 97> steps{};
};
struct Progression {
  unsigned r0, c0, layers, r1, c1, order;
};
struct Header {
  unsigned flags = 0, order = 0, layers = 0, transform = 0;
  std::array<Coding, 4> coding{};
  std::array<Quantization, 4> quant{};
  std::array<unsigned, 4> roi{};
  Bytes poc;
};
struct Part {
  unsigned tile, index, total;
  Bytes header, body, packed;
};
struct Plane {
  Rect bounds;
  List<double> pixels;
  explicit Plane(Workspace& memory) : bounds{}, pixels(&memory) {}
};
using Planes = std::array<Plane, 4>;

void decode_tile(Workspace& memory, const Grid& grid, Rect tile, Header& header,
                 std::span<const Part> parts, bool ppm, Planes& planes);
void parse_header(Workspace& memory, Reader in, const Grid& grid, Header& header,
                  List<std::byte>& packed, bool main, bool first);

}  // namespace vellum::codec::jpx
