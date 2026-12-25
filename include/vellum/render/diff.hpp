#pragma once

/**
 * @file vellum/render/diff.hpp
 * @ingroup vellum_render
 * @brief Word-level Myers text diff and pixel-level visual PDF page comparison.
 */

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "vellum/content/layout.hpp"
#include "vellum/render/rasterizer.hpp"

namespace vellum::render {

enum class DiffKind { Unchanged, Removed, Added };

/// One word in reading order. Bounds use each page's rotated, cropped visual
/// coordinates in points. Matching words can have different positions.
struct DiffSpan {
  DiffKind kind;
  std::string text;
  std::optional<Rect> before;
  std::optional<Rect> after;
};

struct VisualDiff {
  Pixmap image;
  std::size_t changed_pixels = 0;
  double changed_percent = 0;
};

struct PageDiff {
  std::vector<DiffSpan> spans;
  Pixmap before, after;
  VisualDiff visual;
};

/// Shortest edit script, bounded by the supplied work budget.
[[nodiscard]] Result<std::vector<DiffSpan>> diff_text(const content::PageLayout& before,
                                                      const content::PageLayout& after,
                                                      std::size_t max_work = 100'000'000);

/// Top-left aligned, opaque page renders. The denominator is the enclosing
/// rectangle. Pixels belonging to just one page count even on blank paper.
[[nodiscard]] Result<VisualDiff> diff_pixels(const Pixmap& before, const Pixmap& after,
                                             std::size_t max_pixels = RasterOptions{}.max_pixels);

/// Zero-based page indices. Pass nullopt on one side for an inserted/deleted page.
[[nodiscard]] Result<PageDiff> compare_pages(const doc::Document& before,
                                             std::optional<std::size_t> left,
                                             const doc::Document& after,
                                             std::optional<std::size_t> right, double dpi = 144,
                                             const DisplayListOptions& left_options = {},
                                             const DisplayListOptions& right_options = {});

}  // namespace vellum::render
