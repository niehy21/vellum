#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include "vellum/content/geometry.hpp"

namespace vellum::studio {

enum class PageLayoutMode { Single, Continuous, TwoPage, TwoPageCover };

// Virtual document coordinates are unscaled points. Each sheet uses the same
// top-left, rotated crop-box origin as editing, text extraction and rendering.
class PageLayout {
public:
  struct Window {
    std::vector<std::size_t> visible;
    std::optional<std::size_t> prefetch;
  };

  // Build once per document revision/layout (and page turn in Single mode).
  void reset(std::span<const content::Rect> sheets, PageLayoutMode mode, std::size_t current,
             double gap = 18);
  content::Rect bounds() const { return bounds_; }
  double row_height() const { return row_height_; }
  content::Rect page(std::size_t index) const { return pages_[index]; }
  content::Point to_document(std::size_t index, content::Point local) const;
  content::Point to_page(std::size_t index, content::Point point) const;
  // O(log row count + visible pages), including partially visible spreads.
  Window window(content::Rect view, bool backwards = false) const;
  std::optional<std::size_t> hit(content::Point point) const;
  std::size_t current(content::Point center, std::size_t preferred) const;

private:
  struct Row {
    std::size_t first, last;
    double top, bottom;
  };
  std::vector<Row> rows_;
  std::vector<content::Rect> pages_;
  content::Rect bounds_;
  double row_height_ = 0;
};

}  // namespace vellum::studio
