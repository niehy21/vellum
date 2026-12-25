#pragma once

/**
 * @file vellum/content/layout.hpp
 * @ingroup vellum_content
 * @brief Reading-order layout analyzer producing words, lines, paragraphs, tables, and Markdown/JSON exports.
 */

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "vellum/content/extractor.hpp"

namespace vellum::content {

/// Layouts own their text and geometry. All bounds use PageText visual coordinates.
struct TextWord {
  std::string text;
  Rect bbox{};
  std::vector<TextGlyph> glyphs;  // Separating whitespace is omitted.
};

struct TextLine {
  std::string text;
  Rect bbox{};
  Point baseline_origin{};
  Point direction{};
  double font_size = 0;
  std::vector<TextWord> words;
};

/// Row i uses the words of TextBlock::lines[i]. Cells index these words so the
/// full geometry is available without a second copy of the glyphs.
struct TextTableCell {
  std::string text;
  Rect bbox{};
  std::size_t first_word = 0;
  std::size_t word_count = 0;
};

struct TextTable {
  std::vector<std::vector<TextTableCell>> rows;
};

enum class BlockKind { Heading, Paragraph, ListItem, Table };

struct TextBlock {
  BlockKind kind = BlockKind::Paragraph;
  Rect bbox{};
  std::vector<TextLine> lines;
  int heading_level = 0;  // 1..3 for headings.
  std::optional<TextTable> table;
};

struct PageLayout {
  std::size_t page_index = 0;
  double page_width = 0;
  double page_height = 0;
  std::vector<TextBlock> blocks;  // Reading order, including across columns.
};

[[nodiscard]] PageLayout analyze_layout(const PageText& page);
[[nodiscard]] std::string format_plain_text(const PageLayout& page);
[[nodiscard]] std::string format_markdown(const PageLayout& page);
/// UTF-8 JSON with pages -> blocks -> lines -> words -> glyphs. Bounding boxes
/// are [x0, y0, x1, y1]. A negative indent produces compact output. Output
/// is capped at SecurityLimits::max_decompressed_bytes (default limits here,
/// document limits for extract_text_json).
[[nodiscard]] Result<std::string> format_text_json(std::span<const PageLayout> pages,
                                                   int indent = 2);

/// Page selection follows TextExtractor::extract_document (empty selects all).
[[nodiscard]] Result<std::string> extract_text(const doc::Document& document,
                                               std::span<const std::size_t> page_indices = {},
                                               ExtractOptions opts = {});
[[nodiscard]] Result<std::string> extract_markdown(const doc::Document& document,
                                                   std::span<const std::size_t> page_indices = {},
                                                   ExtractOptions opts = {});
[[nodiscard]] Result<std::string> extract_text_json(const doc::Document& document,
                                                    std::span<const std::size_t> page_indices = {},
                                                    ExtractOptions opts = {}, int indent = 2);

}  // namespace vellum::content
