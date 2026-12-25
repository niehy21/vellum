#include <algorithm>
#include <cmath>

#include "jpx_tier1.hpp"
#include "vellum/core/result.hpp"

namespace vellum::codec::jpx {
namespace {

// T.800 F.3.6. Even and odd refer to the component grid, not the tile.
// Interleave while copying to scratch so the same kernel handles both axes.
void synthesize(double* data, std::size_t stride, std::size_t even, bool reversible,
                std::span<double> samples) {
  const auto count = samples.size();
  if (count == 1) {
    if (even != 0) {
      data[0] *= 0.5;
    }
    return;
  }

  constexpr double k = 1.230174104914001;
  const auto odd = 1 - even;
  std::size_t source = 0;
  for (auto i = even; i < count; i += 2) {
    samples[i] = data[stride * source++] * (reversible ? 1.0 : k);
  }
  for (auto i = odd; i < count; i += 2) {
    samples[i] = data[stride * source++] * (reversible ? 1.0 : 1.0 / k);
  }

  // Whole-sample symmetric extension just repeats the opposite neighbour
  // at an endpoint. Apply each lifting step to one parity at a time.
  const auto lift = [&](std::size_t first, auto update) {
    for (auto i = first; i < count; i += 2) {
      const auto left = i == 0 ? 1 : i - 1;
      const auto right = i + 1 == count ? i - 1 : i + 1;
      samples[i] += update(samples[left] + samples[right]);
    }
  };

  if (reversible) {
    // Integer 5/3 lifting (F-6). Use floor for negative sums as well.
    lift(even, [](double sum) { return -std::floor((sum + 2) / 4); });
    lift(odd, [](double sum) { return std::floor(sum / 2); });
  } else {
    // Irreversible 9/7 lifting (F-7, Table F.4), in inverse order.
    lift(even, [](double sum) { return -0.443506852043971 * sum; });
    lift(odd, [](double sum) { return -0.882911075530934 * sum; });
    lift(even, [](double sum) { return 0.052980118572961 * sum; });
    lift(odd, [](double sum) { return 1.586134342059924 * sum; });
  }
  for (std::size_t i = 0; i < count; ++i) {
    data[i * stride] = samples[i];
  }
}

}  // namespace

void inverse_dwt(std::span<double> buffer, std::size_t stride, unsigned x0, unsigned y0,
                 unsigned width, unsigned height, bool reversible, std::span<double> scratch) {
  if (!width || !height) {
    return;
  }
  if (stride < width || buffer.size() < width || (buffer.size() - width) / stride < height - 1 ||
      scratch.size() < std::max(width, height)) {
    throw Error{ErrorCode::CodecError, 0, "Invalid JPEG 2000 synthesis rectangle"};
  }
  // With reversible rounding the horizontal-then-vertical order matters.
  for (std::size_t y = 0; y < height; ++y) {
    synthesize(buffer.data() + y * stride, 1, x0 & 1U, reversible, scratch.first(width));
  }
  for (std::size_t x = 0; x < width; ++x) {
    synthesize(buffer.data() + x, stride, y0 & 1U, reversible, scratch.first(height));
  }
}

}  // namespace vellum::codec::jpx
