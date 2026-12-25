#include "raster_scan.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace vellum::render::detail {
namespace {

Error crossing_limit() {
  return {ErrorCode::ContainerLimitExceeded, 0, "Too many raster edge crossings"};
}

// ceil(p - .5) for nonnegative sample coordinates, including exact ties.
// A device coordinate has up to 32 integer bits plus three for oversampling.
std::int64_t first_sample(double p) {
  const auto i = static_cast<std::int64_t>(p);
  return i + (p - static_cast<double>(i) > .5);
}

}  // namespace

Result<void> ScanConverter::scan(const Polylines& lines, FillRule rule, const Span& paint) {
  active_.clear();
  edges_.clear();
  auto available = crossings_left_.load(std::memory_order_relaxed);
  std::size_t crossings = 0;
  double last = top_;
  for (const auto& line : lines) {
    if (line.points.size() < 3) {
      continue;
    }
    // A fill implicitly closes even an open subpath. Always interpolate an
    // edge in the same direction, so reversed edges coincide exactly.
    Point previous = line.points.back();
    for (auto point : line.points) {
      Point a{previous.x * scale_, previous.y * scale_};
      Point b{point.x * scale_, point.y * scale_};
      previous = point;
      if (!std::isfinite(b.x) || !std::isfinite(b.y) || !std::isfinite(b.y - a.y)) {
        return Error{ErrorCode::SyntaxError, 0, "Non-finite device coordinate"};
      }
      const int winding = a.y < b.y ? 1 : -1;
      if (a.y > b.y) {
        std::swap(a, b);
      }
      if (a.y != b.y && b.y > top_ && a.y < bottom_) {
        // A narrow page with a tall zigzag can fit the point and pixel
        // budgets yet require billions of intersections. Charge [lo, hi)
        // up front, counting only the sample rows in this band.
        const auto lo = first_sample(std::max<double>(a.y, top_) * samples_);
        const auto hi = first_sample(std::min<double>(b.y, bottom_) * samples_);
        if (static_cast<std::uint64_t>(hi - lo) > available - crossings) {
          return crossing_limit();
        }
        crossings += static_cast<std::size_t>(hi - lo);
        edges_.push_back({a, b, winding});
        last = std::max(last, b.y);
      }
    }
  }
  if (!crossings) {
    return {};
  }
  // Reserve once per shape, before painting. The counter never wraps even
  // when several bands compete for the last crossings of the shared budget.
  while (!crossings_left_.compare_exchange_weak(available, available - crossings,
                                                std::memory_order_relaxed)) {
    if (available < crossings) {
      return crossing_limit();
    }
  }
  std::ranges::sort(edges_, {}, [](const Edge& edge) { return edge.lo.y; });
  const auto first = static_cast<std::uint32_t>(std::max<double>(top_, edges_.front().lo.y));
  auto next = edges_.begin();
  double expires = std::numeric_limits<double>::infinity();
  for (auto y = first; y < bottom_ && y < last; ++y) {
    auto left = width_;
    std::uint32_t right = 0;
    // Store the finite difference of the row. A fractional endpoint adds
    // part of a step here and the remainder one pixel later. Interior pixels
    // cost a single prefix sum, independent of the number of vertical samples.
    const auto endpoint = [&](double x, double sign) {
      x = std::clamp(x - left_, 0., static_cast<double>(width_));
      const auto i = samples_ == 1 ? static_cast<std::uint32_t>(first_sample(x))
                                   : static_cast<std::uint32_t>(x);
      // Dyadic coverage keeps the prefix sum exact when a crop collapses
      // crossings to its left edge. Take one extra bit for exact rounding
      // without a library call at each subpixel endpoint.
      const auto fine = static_cast<std::int64_t>((x - i) * 0x1p41);
      const auto fraction = samples_ == 1 ? 0. : static_cast<double>((fine + 1) >> 1) * 0x1p-40;
      left = std::min(left, i);
      right = std::max(right, i + 1);
      row_[i] += sign * (1 - fraction);
      row_[i + 1] += sign * fraction;
    };

    for (int s = 0; s < samples_; ++s) {
      const double sy = y + (s + 0.5) / samples_;
      // Half-open [lo, hi) counts a shared vertex exactly once. At a
      // local extremum the two coincident crossings cancel one another.
      if (sy >= expires) {
        expires = std::numeric_limits<double>::infinity();
        std::size_t kept = 0;
        for (const auto* edge : active_) {
          if (edge->hi.y > sy) {
            active_[kept++] = edge;
            expires = std::min(expires, edge->hi.y);
          }
        }
        active_.resize(kept);
      }
      while (next != edges_.end() && next->lo.y <= sy) {
        if (next->hi.y > sy) {
          active_.push_back(&*next);
          expires = std::min(expires, next->hi.y);
        }
        ++next;
      }
      const auto intersect = [sy](const Edge* edge) {
        const auto a = edge->lo, b = edge->hi;
        return a.x == b.x ? a.x : std::lerp(a.x, b.x, (sy - a.y) / (b.y - a.y));
      };
      // With only two crossings, both fill rules cover one interval.
      if (active_.size() == 2) {
        const auto a = intersect(active_[0]), b = intersect(active_[1]);
        endpoint(std::min(a, b), 1.);
        endpoint(std::max(a, b), -1.);
        continue;
      }
      hits_.clear();
      for (const auto* edge : active_) {
        hits_.push_back({intersect(edge), edge->winding});
      }
      if (hits_.size() <= 12) {
        for (std::size_t i = 1; i < hits_.size(); ++i) {
          const auto hit = hits_[i];
          auto j = i;
          while (j && hits_[j - 1].x > hit.x) {
            hits_[j] = hits_[j - 1];
            --j;
          }
          hits_[j] = hit;
        }
      } else {
        std::ranges::sort(hits_, {}, &Crossing::x);
      }
      int winding = 0;
      for (auto hit : hits_) {
        const bool inside = winding != 0;
        if (rule == FillRule::EvenOdd) {
          winding ^= 1;
        } else {
          winding += hit.winding;
        }
        if (inside != (winding != 0)) {
          endpoint(hit.x, inside ? -1. : 1.);
        }
      }
    }
    if (left < right) {
      double coverage = 0;
      const auto end = std::min(right, width_);
      for (auto x = left; x < end; ++x) {
        coverage += row_[x];
        row_[x] = std::clamp(coverage / samples_, 0., 1.);
      }
      if (left < end) {
        paint(y, left_ + left, std::span(row_).subspan(left, end - left));
      }
      std::ranges::fill(std::span(row_).subspan(left, right - left + 1), 0.);
    }
  }
  return {};
}

}  // namespace vellum::render::detail
