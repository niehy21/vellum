#pragma once

#include <cstddef>
#include <span>

namespace vellum::codec::jpx {

// One arithmetic or bypass segment, assembled across all contributing layers.
struct Segment {
  unsigned passes;
  std::span<const std::byte> bytes;
};

// Write one rectangular code-block into a packed sub-band. The bit-plane
// count includes Maxshift and excludes the leading all-zero planes.
void decode_block(std::span<const Segment> segments, unsigned style, unsigned orientation,
                  unsigned bitplanes, unsigned roi_shift, bool reversible, double step,
                  std::span<double> output, std::size_t stride, unsigned width, unsigned height);

// One level of in-place synthesis. The low-pass bands occupy the left/top
// of the rectangle. Scratch must hold the longer of one row or one column.
void inverse_dwt(std::span<double> buffer, std::size_t stride, unsigned x0, unsigned y0,
                 unsigned width, unsigned height, bool reversible, std::span<double> scratch);

}  // namespace vellum::codec::jpx
