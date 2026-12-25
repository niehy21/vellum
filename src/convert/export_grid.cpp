#include <algorithm>
#include <cmath>
#include <iterator>
#include <map>
#include <numeric>
#include <utility>

#include "../content/word_boundary.hpp"
#include "export_internal.hpp"

namespace vellum::convert::detail {
namespace {

using namespace content;

using Range = std::pair<int, int>;
using Rules = std::map<int, std::vector<Range>>;

// Half-point bins absorb rounding between adjacent cells. Bound conversion
// before casting: PDF paths can contain extremely large finite coordinates.
int bin(double value) {
  if (!std::isfinite(value)) {
    return 0;
  }
  return static_cast<int>(std::round(std::clamp(value, -1e7, 1e7) * 2));
}

struct Borders {
  Rules horizontal, vertical;
  void add(Point from, Point to) {
    const int x = bin(from.x), y = bin(from.y);
    const int u = bin(to.x), v = bin(to.y);
    if (y == v && std::abs(x - u) >= 6) {
      horizontal[y].push_back(std::minmax(x, u));
    } else if (x == u && std::abs(y - v) >= 6) {
      vertical[x].push_back(std::minmax(y, v));
    }
  }
};

void coalesce(Rules& rules) {
  for (auto& [position, spans] : rules) {
    std::ranges::sort(spans);
    std::size_t kept = 0;
    for (const auto& [lo, hi] : spans) {
      if (kept && spans[kept - 1].second + 1 >= lo) {
        spans[kept - 1].second = std::max(spans[kept - 1].second, hi);
      } else {
        spans[kept++] = {lo, hi};
      }
    }
    spans.resize(kept);
  }
}

Borders borders(const render::DisplayList& display) {
  Borders result;
  using Kind = render::PathSegment::Kind;
  for (std::size_t i = 0; i < std::min(display.first_annotation, display.commands.size()); ++i) {
    const auto& command = display.commands[i];
    if (const auto* stroke = std::get_if<render::StrokePath>(&command);
        stroke && stroke->color.a > 0) {
      Point start, previous;
      for (const auto& segment : stroke->path.segments) {
        if (segment.kind == Kind::MoveTo) {
          start = previous = segment.p1;
        } else if (segment.kind == Kind::CubicTo) {
          previous = segment.p3;
        } else {
          const auto next = segment.kind == Kind::Close ? start : segment.p1;
          result.add(previous, next);
          previous = next;
        }
      }
    } else if (const auto* fill = std::get_if<render::FillPath>(&command);
               fill && fill->color.a > 0 && fill->path.segments.size() == 5) {
      const auto box = fill->path.bounds();
      if (box.width() <= 2) {
        const double x = std::midpoint(box.x0, box.x1);
        result.add({x, box.y0}, {x, box.y1});
      } else if (box.height() <= 2) {
        const double y = std::midpoint(box.y0, box.y1);
        result.add({box.x0, y}, {box.x1, y});
      }
    }
  }
  coalesce(result.horizontal);
  coalesce(result.vertical);
  return result;
}

struct Grid {
  std::vector<int> x, y;
};

Error too_complex() {
  return {ErrorCode::ContainerLimitExceeded, 0, "Table grid exceeds export limits"};
}

// Stroke segments may form complete row outlines, single cells or full-page
// rules. Intersect matching top/bottom spans with vertical segments that
// actually reach both edges. Bound this cross-product independently of the
// number of paths to avoid quadratic work on adversarial artwork.
Result<std::vector<Grid>> find_grids(const Borders& rules, std::size_t budget) {
  std::map<Range, std::vector<int>> bands;
  for (const auto& [y, spans] : rules.horizontal) {
    for (const auto& span : spans) {
      bands[span].push_back(y);
    }
  }
  std::vector<Grid> grids;
  for (const auto& [span, lines] : bands) {
    for (std::size_t i = 1; i < lines.size(); ++i) {
      const auto top = lines[i - 1], bottom = lines[i];
      std::vector<int> x;
      auto column = rules.vertical.lower_bound(span.first);
      while (column != rules.vertical.end() && column->first <= span.second) {
        if (budget == 0) {
          return too_complex();
        }
        --budget;
        const auto& parts = column->second;
        const auto it = std::ranges::upper_bound(parts, top + 1, {}, &Range::first);
        if (it != parts.begin() && std::prev(it)->second >= bottom - 1) {
          x.push_back(column->first);
        }
        ++column;
      }
      if (x.size() < 3 || x.front() != span.first || x.back() != span.second) {
        continue;
      }
      if (!grids.empty() && grids.back().x == x && grids.back().y.back() == top) {
        grids.back().y.push_back(bottom);
      } else {
        grids.push_back({std::move(x), {top, bottom}});
      }
    }
  }
  return grids;
}

struct Field {
  TextLine* line;
  std::size_t order, first, count;
  Rect box;
  double y() const { return line->baseline_origin.y; }
};

using Row = std::vector<Field>;
using Replacements = std::map<std::size_t, TextBlock>;

// Insert each recovered grid at the first contributing source line. Keep the
// original order and block roles for text above, below and alongside it.
void replace_consumed(PageLayout& page, Replacements& tables) {
  if (tables.empty()) {
    return;
  }
  std::size_t order = 0;
  std::vector<TextBlock> result;
  for (auto& block : page.blocks) {
    TextBlock remaining;
    for (std::size_t i = 0; i < block.lines.size(); ++i) {
      auto& line = block.lines[i];
      ++order;
      if (line.text.empty()) {
        if (!remaining.lines.empty()) {
          result.push_back(std::move(remaining));
          remaining = {};
        }
        if (const auto it = tables.find(order); it != tables.end()) {
          result.push_back(std::move(it->second));
        }
      } else {
        remaining.kind = block.kind;
        remaining.heading_level = block.heading_level;
        if (block.table) {
          if (!remaining.table) {
            remaining.table.emplace();
          }
          remaining.table->rows.push_back(std::move(block.table->rows[i]));
        }
        remaining.bbox = remaining.bbox.union_with(line.bbox);
        remaining.lines.push_back(std::move(line));
      }
    }
    if (!remaining.lines.empty()) {
      result.push_back(std::move(remaining));
    }
  }
  page.blocks = std::move(result);
}

void append_words(TextLine& line, TextTableCell& cell, const Field& field) {
  auto& source = *field.line;
  if (line.words.empty()) {
    line.baseline_origin = source.baseline_origin;
    line.direction = source.direction;
  }
  for (auto& word : std::span(source.words).subspan(field.first, field.count)) {
    if (cell.word_count && content::detail::adjacent_cjk(cell.text, word.text)) {
      auto& last = line.words.back();
      last.bbox = last.bbox.union_with(word.bbox);
      last.text += word.text;
      cell.text += word.text;
      std::ranges::move(word.glyphs, std::back_inserter(last.glyphs));
    } else {
      if (cell.word_count) {
        cell.text += ' ';
      }
      cell.text += word.text;
      line.words.push_back(std::move(word));
      ++cell.word_count;
    }
  }
  cell.bbox = cell.bbox.union_with(field.box);
  line.font_size = std::max(line.font_size, source.font_size);
  line.bbox = line.bbox.union_with(field.box);
  source.text.clear();
}

// A wrapped field may occupy several PageLayout lines. Use the actual cell
// borders to collect every word in baseline order, retaining blank cells.
Result<void> ruled_tables(PageLayout& page, const std::vector<Grid>& grids,
                          const SecurityLimits& limits) {
  if (grids.empty()) {
    return {};
  }
  std::vector<Field> lines;
  std::size_t order = 0;
  for (auto& block : page.blocks) {
    for (auto& line : block.lines) {
      ++order;
      if (line.direction.x >= .99 && !line.words.empty()) {
        lines.push_back({&line, order, 0, line.words.size(), line.bbox});
      }
    }
  }
  std::ranges::sort(lines, {}, [](const Field& f) { return std::pair{f.y(), f.box.x0}; });
  auto probes = limits.max_content_ops;
  auto cells_left = std::min(limits.max_container_elements,
                             limits.max_decompressed_bytes / (sizeof(TextTableCell) + sizeof(Row)));
  Replacements tables;
  for (const auto& grid : grids) {
    const auto columns = grid.x.size() - 1;
    const auto rows = grid.y.size() - 1;
    if (columns > cells_left / rows) {
      return too_complex();
    }
    cells_left -= columns * rows;
    std::vector<Row> cells(columns * rows);
    auto first = order + 1;
    std::size_t occupied = 0;
    auto source = std::ranges::lower_bound(lines, grid.y.front() * .5, {}, &Field::y);
    for (; source != lines.end() && source->y() < grid.y.back() * .5; ++source) {
      auto& line = *source->line;
      if (source->count > probes) {
        return too_complex();
      }
      probes -= source->count;
      if (line.text.empty() || line.bbox.x0 < grid.x.front() * .5 - .5 ||
          line.bbox.x1 > grid.x.back() * .5 + .5) {
        continue;
      }
      const auto row = static_cast<std::size_t>(std::ranges::upper_bound(grid.y, source->y() * 2) -
                                                grid.y.begin() - 1);
      for (std::size_t j = 0; j < line.words.size(); ++j) {
        const auto box = line.words[j].bbox;
        if (!std::isfinite(box.x0) || !std::isfinite(box.x1)) {
          return Error{ErrorCode::SyntaxError, 0, "Invalid grid coordinates"};
        }
        const double x = std::clamp(std::midpoint(box.x0, box.x1) * 2, double(grid.x.front()),
                                    double(grid.x.back()) - .25);
        const auto col =
            static_cast<std::size_t>(std::ranges::upper_bound(grid.x, x) - grid.x.begin() - 1);
        auto& fields = cells[row * columns + col];
        if (fields.empty()) {
          ++occupied;
        }
        fields.push_back({&line, source->order, j, 1, box});
      }
      first = std::min(first, source->order);
    }
    if (occupied < 2) {
      continue;
    }
    TextBlock table;
    table.kind = BlockKind::Table;
    auto& data = table.table.emplace().rows;
    for (std::size_t r = 0; r < rows; ++r) {
      auto& line = table.lines.emplace_back();
      auto& row = data.emplace_back();
      for (std::size_t c = 0; c < columns; ++c) {
        auto& cell = row.emplace_back();
        cell.first_word = line.words.size();
        for (const auto& field : cells[r * columns + c]) {
          append_words(line, cell, field);
        }
        if (c) {
          line.text += '\t';
        }
        line.text += cell.text;
      }
      table.bbox = table.bbox.union_with(line.bbox);
    }
    tables.emplace(first, std::move(table));
  }
  replace_consumed(page, tables);
  return {};
}
// The normal layout pass is conservative about widely separated newspaper
// columns. Recover short aligned fields that it left in different paragraphs,
// including partially empty rows and tables with only string values.
std::vector<Row> find_rows(PageLayout& page) {
  std::vector<Field> fields;
  std::size_t order = 0;
  for (auto& block : page.blocks) {
    if (block.kind != BlockKind::Paragraph) {
      order += block.lines.size();
      continue;
    }
    for (auto& line : block.lines) {
      ++order;
      if (line.direction.x < .99 || line.words.empty()) {
        continue;
      }
      std::size_t start = 0;
      Rect box;
      for (std::size_t i = 0; i < line.words.size(); ++i) {
        const auto& word = line.words[i];
        if (i && word.bbox.x0 - box.x1 > .9 * line.font_size) {
          fields.push_back({&line, order, start, i - start, box});
          start = i;
          box = {};
        }
        box = box.union_with(word.bbox);
      }
      fields.push_back({&line, order, start, line.words.size() - start, box});
    }
  }
  std::ranges::sort(fields, {}, &Field::y);
  std::vector<Row> rows;
  for (const auto& field : fields) {
    if (rows.empty() || field.y() - rows.back().front().y() > field.line->font_size * .3) {
      rows.emplace_back();
    }
    rows.back().push_back(field);
  }
  for (auto& row : rows) {
    std::ranges::sort(row, {}, [](const auto& field) { return field.box.x0; });
  }
  return rows;
}

bool matches(const Field& a, const Field& b) {
  const double tolerance = .8 * std::min(a.line->font_size, b.line->font_size);
  return std::abs(a.box.x0 - b.box.x0) <= tolerance || std::abs(a.box.x1 - b.box.x1) <= tolerance ||
         std::abs(a.box.x0 + a.box.x1 - b.box.x0 - b.box.x1) <= tolerance;
}

using AlignedRow = std::vector<const Field*>;

bool align_row(const Row& header, const Row& row, AlignedRow& aligned) {
  if (row.size() > header.size() || row.size() < (header.size() + 1) / 2) {
    return false;
  }
  std::size_t col = 0;
  for (const auto& field : row) {
    if (field.count > 6) {
      return false;
    }
    while (col < header.size() && !matches(header[col], field)) {
      ++col;
    }
    if (col == header.size()) {
      return false;
    }
    aligned.resize(col + 1);
    aligned[col++] = &field;
  }
  aligned.resize(header.size());
  return true;
}

void aligned_tables(PageLayout& page) {
  const auto rows = find_rows(page);
  std::map<std::size_t, TextBlock> tables;
  for (std::size_t start = 0; start < rows.size();) {
    const auto& header = rows[start];
    const auto em = header.front().line->font_size;
    if (header.size() < 2 ||
        std::ranges::any_of(header, [](const Field& f) { return f.count > 6; })) {
      ++start;
      continue;
    }
    std::vector<AlignedRow> grid;
    std::size_t complete = 0;
    for (std::size_t i = start; i < rows.size(); ++i) {
      if (i > start && rows[i].front().y() - rows[i - 1].front().y() > 3 * em) {
        break;
      }
      AlignedRow row;
      if (!align_row(header, rows[i], row)) {
        break;
      }
      grid.push_back(std::move(row));
      if (rows[i].size() >= 2) {
        complete = grid.size();
      } else if (grid.size() - complete > 1) {
        break;
      }
    }
    if (complete < 2) {
      ++start;
      continue;
    }
    grid.resize(complete);
    start += complete;
    TextBlock table;
    table.kind = BlockKind::Table;
    auto& cells = table.table.emplace().rows;
    auto first = header.front().order;
    for (const auto& row : grid) {
      auto& line = table.lines.emplace_back();
      auto& row_cells = cells.emplace_back();
      for (const auto* field : row) {
        auto& cell = row_cells.emplace_back();
        cell.first_word = line.words.size();
        if (row_cells.size() > 1) {
          line.text += '\t';
        }
        if (!field) {
          continue;
        }
        first = std::min(first, field->order);
        append_words(line, cell, *field);
        line.text += cell.text;
      }
      table.bbox = table.bbox.union_with(line.bbox);
    }
    tables.emplace(first, std::move(table));
  }

  replace_consumed(page, tables);
}

}  // namespace

Result<void> recover_tables(content::PageLayout& page, const render::DisplayList& display,
                            const SecurityLimits& limits) {
  if (page.blocks.empty()) {
    return {};
  }
  auto grids = find_grids(borders(display), limits.max_content_ops);
  if (!grids) {
    return grids.error();
  }
  if (auto ok = ruled_tables(page, grids.value(), limits); !ok) {
    return ok;
  }
  aligned_tables(page);
  return {};
}

}  // namespace vellum::convert::detail
