#pragma once

#include <cstddef>
#include <span>

#include "vellum/core/result.hpp"

namespace vellum::codec::detail {

struct JpegHeader {
  unsigned width, height, components, precision;
  bool adobe;
};

// Walk the marker segments (including SOF0/SOF2) without decoding pixels.
[[nodiscard]] Result<JpegHeader> read_jpeg_header(std::span<const std::byte> input,
                                                  const SecurityLimits& limits);

}  // namespace vellum::codec::detail
