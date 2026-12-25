#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "vellum/core/result.hpp"

namespace vellum::convert::detail {

enum Style : unsigned { Bold = 1, Italic = 2, Code = 4 };

struct Run {
  std::string text;
  unsigned style = 0;
  std::shared_ptr<const std::string> uri{};
};

using Cell = std::vector<Run>;

enum class Kind { Paragraph, Heading, ListItem, Pre, Rule, Row };

struct Block {
  Kind kind;
  unsigned level = 0;  // Heading level or list indentation.
  bool header = false;
  bool table_start = false;
  std::vector<Cell> cells{};
};

/// Blocks are flat, in reading order. Only table rows can have multiple cells.
[[nodiscard]] Result<std::vector<Block>> parse_markup(std::string_view input, bool html,
                                                      const SecurityLimits& limits);

}  // namespace vellum::convert::detail
