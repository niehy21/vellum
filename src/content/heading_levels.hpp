#pragma once
#include <algorithm>
#include <map>

#include "vellum/content/layout.hpp"

namespace vellum::content::detail {
// Layout distinguishes three broad levels. If e.g. a page title and its
// section headings both fall in the largest tier, retain their relative
// hierarchy in the six levels available in HTML and Word.
inline void refine_headings(PageLayout& page) {
  std::map<double, int, std::greater<>> ranks;
  for (const auto& block : page.blocks) {
    if (block.kind == BlockKind::Heading) {
      ranks.emplace(block.lines.front().font_size, block.heading_level);
    }
  }
  double previous = 0;
  int level = 0;
  for (auto& [size, rank] : ranks) {
    if (previous == 0 || size < .96 * previous) {
      level = std::min(6, std::max(rank, level + 1));
      previous = size;
    }
    rank = level;
  }
  for (auto& block : page.blocks) {
    if (block.kind == BlockKind::Heading) {
      block.heading_level = ranks.at(block.lines.front().font_size);
    }
  }
}
}  // namespace vellum::content::detail
