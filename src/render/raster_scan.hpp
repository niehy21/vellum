#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

#include "raster_geometry.hpp"

namespace vellum::render::detail {

// Scan one horizontal band. Spans are in absolute device coordinates.
// Reuse the working buffers across paint operations, including individual glyphs.
class ScanConverter {
public:
  using Span = std::function<void(std::uint32_t y, std::uint32_t x, std::span<const double>)>;

  ScanConverter(std::uint32_t left, std::uint32_t width, std::uint32_t top, std::uint32_t bottom,
                double scale, bool aa, std::atomic_size_t& crossings_left)
      : left_(left),
        width_(width),
        top_(top),
        bottom_(bottom),
        scale_(scale),
        samples_(aa ? 8 : 1),
        crossings_left_(crossings_left),
        row_(static_cast<std::size_t>(width) + 2) {}

  Result<void> scan(const Polylines& lines, FillRule rule, const Span& paint);

private:
  struct Edge {
    Point lo, hi;
    int winding;
  };

  struct Crossing {
    double x;
    int winding;
  };

  std::uint32_t left_, width_, top_, bottom_;
  double scale_;
  int samples_;
  std::atomic_size_t& crossings_left_;
  std::vector<double> row_;
  std::vector<Edge> edges_;
  std::vector<const Edge*> active_;
  std::vector<Crossing> hits_;
};

}  // namespace vellum::render::detail
