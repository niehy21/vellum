#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>

#include "vellum/core/result.hpp"

namespace vellum::codec::detail {

// Compute the ceiling once. Decoders check count <= ceiling - size before each append.
// A zero ratio disables only the ratio check.
inline std::size_t output_limit(std::size_t input_size, const SecurityLimits& limits) noexcept {
  const auto cap = std::min(limits.max_decompressed_bytes, std::vector<std::byte>{}.max_size());
  const auto ratio = limits.max_expansion_ratio;
  return ratio != 0 && input_size <= cap / ratio ? input_size * ratio : cap;
}

}  // namespace vellum::codec::detail
