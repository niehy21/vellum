#include "page_layout.hpp"

#include <algorithm>
#include <cmath>

namespace vellum::studio {
using content::Point;
using content::Rect;

void PageLayout::reset(std::span<const Rect> sheets, PageLayoutMode mode, std::size_t current,
                       double gap) {
  pages_.assign(sheets.size(), {});
  rows_.clear();
  bounds_ = {};
  row_height_ = 0;
  const bool single = mode == PageLayoutMode::Single;
  gap = std::max(0., gap);
  for (std::size_t i = single ? current : 0; i < sheets.size();) {
    const bool pair =
        mode == PageLayoutMode::TwoPage || (mode == PageLayoutMode::TwoPageCover && i != 0);
    const std::size_t last = pair && i + 1 < sheets.size() ? i + 1 : i;
    const double y = rows_.empty() ? 0 : bounds_.y1 + gap;
    double width = 0, height = 0;
    for (std::size_t p = i; p <= last; ++p) {
      // Isolate malformed sheets so they cannot poison the entire layout with
      // NaNs or hide subsequent valid pages. The renderer reports their error.
      auto box = sheets[p];
      if (box.empty() || !std::isfinite(box.width()) || !std::isfinite(box.height()))
        box = {0, 0, 300, 400};
      const double x = p == i ? 0 : width + gap;
      width = x + box.width();
      height = std::max(height, box.height());
      pages_[p] = {x, y, width, y + box.height()};
    }
    bounds_.x1 = std::max(bounds_.x1, width);
    bounds_.y1 = y + height;
    row_height_ = std::max(row_height_, height);
    rows_.push_back({i, last, y, bounds_.y1});
    if (single)
      break;
    i = last + 1;
  }
  for (const auto& row : rows_) {
    const double offset = (bounds_.x1 - pages_[row.last].x1) / 2;
    for (std::size_t p = row.first; p <= row.last; ++p) {
      pages_[p].x0 += offset;
      pages_[p].x1 += offset;
    }
  }
}

Point PageLayout::to_document(std::size_t index, Point local) const {
  const auto box = page(index);
  return {box.x0 + local.x, box.y0 + local.y};
}

Point PageLayout::to_page(std::size_t index, Point point) const {
  const auto box = page(index);
  return {point.x - box.x0, point.y - box.y0};
}

PageLayout::Window PageLayout::window(Rect view, bool backwards) const {
  Window result;
  if (!bounds_.intersects(view))
    return result;
  auto row = std::ranges::upper_bound(rows_, view.y0, {}, &Row::bottom);
  for (; row != rows_.end() && row->top < view.y1; ++row) {
    for (std::size_t p = row->first; p <= row->last; ++p)
      if (pages_[p].intersects(view))
        result.visible.push_back(p);
  }
  if (!result.visible.empty()) {
    if (backwards && result.visible.front() > 0)
      result.prefetch = result.visible.front() - 1;
    if (!backwards && result.visible.back() + 1 < pages_.size())
      result.prefetch = result.visible.back() + 1;
  }
  return result;
}

std::optional<std::size_t> PageLayout::hit(Point point) const {
  const auto row = std::ranges::lower_bound(rows_, point.y, {}, &Row::bottom);
  if (row != rows_.end()) {
    for (std::size_t p = row->first; p <= row->last; ++p)
      if (pages_[p].contains(point))
        return p;
  }
  return {};
}

std::size_t PageLayout::current(Point center, std::size_t preferred) const {
  if (rows_.empty())
    return preferred;
  auto row = std::ranges::lower_bound(rows_, center.y, {}, &Row::bottom);
  if (row == rows_.end() || (row != rows_.begin() && center.y < (row->top + (row - 1)->bottom) / 2))
    --row;
  if (row->first == row->last)
    return row->first;
  const auto left = pages_[row->first], right = pages_[row->last];
  if (center.y > left.y1)
    return row->last;
  if (center.y > right.y1)
    return row->first;
  // When the binding coincides with the viewport center, retaining the
  // clicked side lets the user work on either page of a fitted spread.
  if (center.x < left.x1)
    return row->first;
  if (center.x > right.x0)
    return row->last;
  return preferred == row->last ? row->last : row->first;
}

}  // namespace vellum::studio
