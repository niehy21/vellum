#include "vellum/content/layout.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <map>
#include <numbers>
#include <string_view>
#include <utility>

#include "utf8.hpp"
#include "vellum/core/json.hpp"
#include "word_boundary.hpp"

namespace vellum::content {
namespace {

// Work in a local frame whose x axis follows glyph advances. Its positive y axis
// points down the page for Western text and to the left for vertical CJK.
struct Position {
  const TextGlyph* glyph;
  double x, end, y, em;
};

Point writing_direction(const TextGlyph& glyph) {
  if (glyph.direction != Point{}) {
    return glyph.direction;
  }
  return glyph.is_vertical ? Point{0, 1} : Point{1, 0};
}

Position project(const TextGlyph& glyph, Point axis) {
  auto origin = glyph.baseline_origin;
  if (glyph.direction == Point{} && origin == Point{}) {
    origin = {glyph.bbox.x0, glyph.is_vertical ? glyph.bbox.y0 : glyph.bbox.y1};
  }
  const double x = origin.x * axis.x + origin.y * axis.y;
  const double y = origin.y * axis.x - origin.x * axis.y;
  const double width =
      std::abs(axis.x) * glyph.bbox.width() + std::abs(axis.y) * glyph.bbox.height();
  const double height =
      std::abs(axis.y) * glyph.bbox.width() + std::abs(axis.x) * glyph.bbox.height();
  const double advance = glyph.advance > 0 ? glyph.advance : width;
  return {&glyph, x, x + advance, y, glyph.font_size > 0 ? glyph.font_size : std::max(1., height)};
}

struct Fragment {
  double left, right;
  TextLine line;
};

struct Row {
  double y;
  std::vector<Fragment> fragments;
};

struct Marker {
  std::size_t length = 0;
  bool numbered = false;
};

Marker list_marker(std::string_view text);

Row segment(double baseline, std::vector<Position>& glyphs, Point axis) {
  std::stable_sort(glyphs.begin(), glyphs.end(),
                   [](const Position& a, const Position& b) { return a.x < b.x; });
  Row row{baseline, {}};
  const Position* prev = nullptr;
  std::size_t spaces = 0;
  for (const auto& pos : glyphs) {
    const auto& glyph = *pos.glyph;
    if (glyph.is_space || detail::whitespace(glyph.utf8)) {
      ++spaces;
      continue;
    }
    if (glyph.utf8.empty()) {
      continue;
    }

    bool split = !prev;
    bool new_word = spaces > 0;
    if (prev) {
      const auto& before = *prev->glyph;
      const double em = std::min(pos.em, prev->em);
      const double gap = pos.x - prev->end - before.char_spacing;
      const double nominal = before.space_width > 0 ? before.space_width : 0.33 * em;
      // A large break leaves separate fragments for the gutter/table pass.
      // Smaller breaks are judged against the font's transformed space glyph.
      // A single explicit space may be stretched by Tw or Tz. Leave a
      // wider tolerance before interpreting it as a column separator.
      split = gap > std::max(spaces == 1 ? 3.0 * em : 1.25 * em, 2 * nominal);
      if (split && gap <= 4 * em) {
        // Hanging markers often have their own Tm, outside the text margin.
        const auto& prefix = row.fragments.back().line.text;
        if (list_marker(prefix).length == prefix.size()) {
          split = false;
        }
      }
      new_word |= detail::word_gap(gap, nominal, before.utf8, glyph.utf8);
    }
    if (split) {
      row.fragments.push_back({pos.x, pos.end, {}});
      auto& line = row.fragments.back().line;
      line.direction = axis;
    }
    auto& fragment = row.fragments.back();
    fragment.right = std::max(fragment.right, pos.end);
    auto& line = fragment.line;
    if (line.words.empty() || new_word) {
      if (!line.words.empty()) {
        line.text += ' ';
      }
      line.words.emplace_back();
    }
    auto& word = line.words.back();
    word.glyphs.push_back(glyph);
    word.bbox = word.bbox.union_with(glyph.bbox);
    word.text += glyph.utf8;
    line.text += glyph.utf8;
    line.bbox = line.bbox.union_with(glyph.bbox);
    if (pos.em > line.font_size) {
      line.font_size = pos.em;
      line.baseline_origin = glyph.baseline_origin;
    }
    prev = &pos;
    spaces = 0;
  }
  return row;
}

std::vector<Row> cluster(std::vector<Position>& glyphs, Point axis) {
  // Anchor a baseline with the largest type first. Small raised/lowered glyphs
  // can join it without pulling the next line into the same cluster.
  std::stable_sort(glyphs.begin(), glyphs.end(),
                   [](const Position& a, const Position& b) { return a.em > b.em; });
  std::map<double, std::vector<Position>> lines;
  for (const auto& pos : glyphs) {
    auto it = lines.lower_bound(pos.y);
    if (it != lines.begin() &&
        (it == lines.end() || pos.y - std::prev(it)->first < it->first - pos.y)) {
      --it;
    }
    if (it != lines.end()) {
      const double em = it->second.front().em;
      if (std::abs(it->first - pos.y) <= (pos.em < em * 0.9 ? 0.58 : 0.35) * em) {
        it->second.push_back(pos);
        continue;
      }
    }
    lines[pos.y].push_back(pos);
  }
  std::vector<Row> rows;
  for (auto& [y, positions] : lines) {
    auto row = segment(y, positions, axis);
    if (!row.fragments.empty()) {
      rows.push_back(std::move(row));
    }
  }
  return rows;
}

double body_size(const std::vector<Row>& rows) {
  std::vector<double> sizes;
  for (const auto& row : rows) {
    for (const auto& part : row.fragments) {
      sizes.push_back(part.line.font_size);
    }
  }
  if (sizes.empty()) {
    return 1;
  }
  auto median = sizes.begin() + static_cast<std::ptrdiff_t>((sizes.size() - 1) / 2);
  std::nth_element(sizes.begin(), median, sizes.end());
  return *median;
}

Marker list_marker(std::string_view text) {
  for (std::string_view bullet : {"\u2022", "\u25cf", "\u25cb", "\u25aa", "\u25e6", "\u2013",
                                  "\u2014", "\u2219", "\u00b7", "-", "*", "+"}) {
    if (text.starts_with(bullet) && (bullet.size() > 1 || text.size() == 1 || text[1] == ' ')) {
      return {bullet.size(), false};
    }
  }
  std::size_t digits = 0;
  while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9') {
    ++digits;
  }
  if (digits && digits < text.size() && (text[digits] == '.' || text[digits] == ')') &&
      (text.size() == digits + 1 || text[digits + 1] == ' ')) {
    return {digits + 1, true};
  }
  return {};
}

struct Region {
  double left, right, top, bottom;  // Extents in the baseline frame.
  TextBlock block;
};

Region single_line(Fragment& part, double y, double body) {
  Region region{part.left, part.right, y, y, {}};
  auto& block = region.block;
  const double ratio = part.line.font_size / body;
  if (list_marker(part.line.text).length) {
    block.kind = BlockKind::ListItem;
  } else if (ratio >= 1.18) {
    block.kind = BlockKind::Heading;
    block.heading_level = ratio >= 1.7 ? 1 : ratio >= 1.4 ? 2 : 3;
  }
  block.bbox = part.line.bbox;
  block.lines.push_back(std::move(part.line));
  return region;
}

bool aligned(const Row& first, const Row& row, double em) {
  if (first.fragments.size() != row.fragments.size()) {
    return false;
  }
  for (std::size_t i = 0; i < first.fragments.size(); ++i) {
    const auto& a = first.fragments[i];
    const auto& b = row.fragments[i];
    if (std::min(std::abs(a.left - b.left), std::abs(a.right - b.right)) > 0.55 * em) {
      return false;
    }
  }
  return true;
}

bool numeric_cell(std::string_view text) {
  return text.find_first_of("0123456789") != text.npos &&
         text.find_first_not_of("0123456789.,%+- $:/()") == text.npos;
}

// Shared baselines also occur in newspaper columns. Look for short, compact
// cells or stronger table evidence (numeric fields or a distinct header).
bool grid(std::span<const Row> rows, double width, double em) {
  const auto& header = rows.front().fragments;
  if (rows.size() < 2 || header.size() < 2) {
    return false;
  }
  std::size_t numeric = 0;
  std::size_t words = 0;
  for (const auto& row : rows) {
    for (const auto& part : row.fragments) {
      words += part.line.words.size();
      numeric += static_cast<std::size_t>(numeric_cell(part.line.text));
    }
  }
  const auto bold = [](const Row& row) {
    return std::ranges::all_of(row.fragments, [](const Fragment& part) {
      return part.line.words.front().glyphs.front().is_bold;
    });
  };
  const double pitch =
      (header.back().left - header.front().left) / static_cast<double>(header.size() - 1);
  const double max_pitch =
      width > 0 ? std::min(15 * em, width * 0.8 / static_cast<double>(header.size())) : 15 * em;
  const auto cells = rows.size() * header.size();
  const bool compact =
      pitch < max_pitch && (words <= cells + cells / 2 || (bold(rows.front()) && !bold(rows[1])));
  return words <= cells * 3 && (numeric >= rows.size() - 1 || compact);
}

Region make_table(std::span<Row> rows) {
  Region region{rows.front().fragments.front().left,
                rows.front().fragments.back().right,
                rows.front().y,
                rows.back().y,
                {}};
  auto& block = region.block;
  block.kind = BlockKind::Table;
  auto& table = block.table.emplace();
  for (auto& row : rows) {
    auto& cells = table.rows.emplace_back();
    auto& line = block.lines.emplace_back();
    line.baseline_origin = row.fragments.front().line.baseline_origin;
    line.direction = row.fragments.front().line.direction;
    for (auto& part : row.fragments) {
      region.left = std::min(region.left, part.left);
      region.right = std::max(region.right, part.right);
      auto& cell = part.line;
      if (!cells.empty()) {
        line.text += '\t';
      }
      line.text += cell.text;
      line.bbox = line.bbox.union_with(cell.bbox);
      line.font_size = std::max(line.font_size, cell.font_size);
      cells.push_back({std::move(cell.text), cell.bbox, line.words.size(), cell.words.size()});
      std::ranges::move(cell.words, std::back_inserter(line.words));
    }
    block.bbox = block.bbox.union_with(line.bbox);
  }
  return region;
}

std::vector<Region> regions(std::span<Row> rows, double width, double body) {
  std::vector<Region> result;
  while (!rows.empty()) {
    std::size_t count = 1;
    if (rows.front().fragments.size() >= 2) {
      while (count < rows.size() && rows[count].y - rows[count - 1].y <= 2.5 * body &&
             aligned(rows.front(), rows[count], body)) {
        ++count;
      }
    }
    auto group = rows.first(count);
    if (grid(group, width, body)) {
      result.push_back(make_table(group));
    } else {
      for (auto& row : group) {
        for (auto& part : row.fragments) {
          result.push_back(single_line(part, row.y, body));
        }
      }
    }
    rows = rows.subspan(count);
  }
  return result;
}

// Sweep possible gutters just before each column start. Crossing lines cost
// support but are allowed, so a spanning title cannot close the entire gutter.
std::optional<double> gutter(std::span<const Region> pieces, double em) {
  if (pieces.size() < 4) {
    return {};
  }
  std::vector<double> starts, ends;
  for (const auto& piece : pieces) {
    starts.push_back(piece.left);
    ends.push_back(piece.right);
  }
  std::ranges::sort(starts);
  std::ranges::sort(ends);
  double best = 0;
  std::optional<double> cut;
  std::size_t left = 0, aligned_end = 0;
  for (std::size_t i = 0; i < starts.size(); ++i) {
    const double start = starts[i];
    if (i && start == starts[i - 1]) {
      continue;
    }
    while (left < i && ends[left] <= start - em) {
      ++left;
    }
    while (aligned_end < starts.size() && starts[aligned_end] <= start + 1.5 * em) {
      ++aligned_end;
    }
    if (left < 2 || aligned_end - i < 2) {
      continue;
    }
    const auto support = std::min(left, starts.size() - i);
    const double score = static_cast<double>(support) * static_cast<double>(aligned_end - i) /
                         (1 + static_cast<double>(i - left));
    if (score > best) {
      best = score;
      cut = start - 0.5 * em;
    }
  }
  return cut;
}

using Blocks = std::vector<TextBlock>;

void paragraphs(std::span<Region> pieces, Blocks& blocks, double em) {
  const Region* prev = nullptr;
  for (auto& piece : pieces) {
    auto& block = piece.block;
    if (prev && block.kind == BlockKind::Paragraph && blocks.back().kind == BlockKind::Paragraph &&
        piece.top > prev->bottom && piece.top - prev->bottom <= 1.65 * em &&
        std::abs(prev->left - piece.left) <= 1.5 * em) {
      auto& paragraph = blocks.back();
      paragraph.bbox = paragraph.bbox.union_with(block.bbox);
      paragraph.lines.push_back(std::move(block.lines.front()));
    } else {
      blocks.push_back(std::move(block));
    }
    prev = &piece;
  }
}

// A band may be ragged or have staggered baselines. Only cut columns whose
// vertical ranges overlap. Recurse within each side to find further gutters.
void reading_order(std::span<Region> pieces, Blocks& blocks, double em, unsigned depth = 0) {
  const auto cut = depth < 16 ? gutter(pieces, em) : std::nullopt;
  if (!cut) {
    paragraphs(pieces, blocks, em);
    return;
  }
  const auto left = [&](const Region& part) { return part.right <= *cut; };
  const auto right = [&](const Region& part) { return part.left >= *cut; };
  const auto band = [&](std::span<Region> lines) {
    // A repeating indent alone is not a gutter. At least one pair of lines
    // on opposite sides must occupy the same vertical strip.
    bool overlap = false;
    for (std::size_t i = 1; i < lines.size(); ++i) {
      if (left(lines[i - 1]) != left(lines[i]) && lines[i].top - lines[i - 1].bottom < 0.9 * em) {
        overlap = true;
        break;
      }
    }
    if (!overlap) {
      paragraphs(lines, blocks, em);
      return;
    }
    const auto middle = std::stable_partition(lines.begin(), lines.end(), left);
    const auto n = static_cast<std::size_t>(middle - lines.begin());
    reading_order(lines.first(n), blocks, em, depth + 1);
    reading_order(lines.subspan(n), blocks, em, depth + 1);
  };

  // A centered running header or footer may be too short to cross the cut.
  // Keep isolated outer rows in place even in that case.
  std::size_t start = 0;
  for (std::size_t i = 0; i < pieces.size(); ++i) {
    const auto& part = pieces[i];
    const bool isolated_top = i == 0 && pieces[1].top - part.bottom > 2 * em;
    const bool isolated_bottom = i + 1 == pieces.size() && part.top - pieces[i - 1].bottom > 2 * em;
    if ((!left(part) && !right(part)) || isolated_top || isolated_bottom) {
      band(pieces.subspan(start, i - start));
      blocks.push_back(std::move(pieces[i].block));
      start = i + 1;
    }
  }
  band(pieces.subspan(start));
}

std::string_view kind_name(BlockKind kind) {
  switch (kind) {
    case BlockKind::Heading:
      return "heading";
    case BlockKind::ListItem:
      return "list_item";
    case BlockKind::Table:
      return "table";
    case BlockKind::Paragraph:
      return "paragraph";
  }
  return {};
}

void markdown_table(std::string& out, const TextTable& table) {
  for (std::size_t i = 0; i < table.rows.size(); ++i) {
    if (i) {
      out += '\n';
    }
    out += '|';
    for (const auto& cell : table.rows[i]) {
      out += ' ';
      for (const char ch : cell.text) {
        if (ch == '|' || ch == '\\') {
          out += '\\';
        }
        out += ch == '\n' || ch == '\r' ? ' ' : ch;
      }
      out += " |";
    }
    if (!i) {
      out += "\n|";
      for (std::size_t col = 0; col < table.rows[i].size(); ++col) {
        out += " --- |";
      }
    }
  }
}

using Json = core::JsonValue;
using Object = Json::Object;

Json bounds(Rect box) {
  return Json::Array{box.x0, box.y0, box.x1, box.y1};
}

Json coordinates(Point point) {
  return Json::Array{point.x, point.y};
}

template <class Range, class Convert>
Json array(const Range& range, Convert convert) {
  Json::Array result;
  result.reserve(range.size());
  for (const auto& value : range) {
    result.push_back(convert(value));
  }
  return result;
}

Json glyph_json(const TextGlyph& glyph) {
  // PDF names are bytes. Match the reversible mapping in the document JSON
  // codec, including for names which are not valid UTF-8.
  std::string name;
  name.reserve(glyph.font_name.size());
  for (const char ch : glyph.font_name) {
    detail::append_utf8(name, static_cast<unsigned char>(ch));
  }
  return Object{{"text", glyph.utf8},
                {"bbox", bounds(glyph.bbox)},
                {"baseline_origin", coordinates(glyph.baseline_origin)},
                {"direction", coordinates(glyph.direction)},
                {"font_name", std::move(name)},
                {"font_size", glyph.font_size},
                {"is_bold", glyph.is_bold},
                {"is_italic", glyph.is_italic},
                {"is_vertical", glyph.is_vertical},
                {"render_mode", glyph.render_mode}};
}

Json word_json(const TextWord& word) {
  Object result{{"text", word.text}, {"bbox", bounds(word.bbox)}};
  result.emplace("glyphs", array(word.glyphs, glyph_json));
  return result;
}

Json line_json(const TextLine& line) {
  Object result{{"text", line.text},
                {"bbox", bounds(line.bbox)},
                {"baseline_origin", coordinates(line.baseline_origin)},
                {"direction", coordinates(line.direction)},
                {"font_size", line.font_size}};
  result.emplace("words", array(line.words, word_json));
  return result;
}

Json block_json(const TextBlock& block) {
  Object result{{"kind", kind_name(block.kind)}, {"bbox", bounds(block.bbox)}};
  result.emplace("lines", array(block.lines, line_json));
  if (block.kind == BlockKind::Heading) {
    result.emplace("heading_level", block.heading_level);
  }
  if (block.table) {
    result.emplace("rows", array(block.table->rows, [](const auto& row) {
                     return array(row, [](const TextTableCell& cell) {
                       return Object{{"text", cell.text},
                                     {"bbox", bounds(cell.bbox)},
                                     {"first_word", static_cast<std::int64_t>(cell.first_word)},
                                     {"word_count", static_cast<std::int64_t>(cell.word_count)}};
                     });
                   }));
  }
  return result;
}

Json page_json(const PageLayout& page) {
  Object result{{"page_index", static_cast<std::int64_t>(page.page_index)},
                {"page_width", page.page_width},
                {"page_height", page.page_height}};
  result.emplace("blocks", array(page.blocks, block_json));
  return result;
}

// Keep just one page's JSON tree alive. In a long document the map nodes for
// every glyph would otherwise be retained alongside the entire output string.
template <class Pages, class Layout>
Result<std::string> write_pages(const Pages& pages, Layout layout, int indent,
                                SecurityLimits limits = {}) {
  if (pages.size() > limits.max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many pages for text JSON"};
  }
  if (limits.max_nesting_depth < 2) {
    return Error{ErrorCode::NestingDepthExceeded, 0, "Text JSON needs a pages array"};
  }
  limits.max_nesting_depth -= 2;
  const auto pad = static_cast<std::size_t>(std::clamp(indent, 0, 128));
  const std::string newline = indent < 0 ? "" : "\n";
  const auto member = newline + std::string(pad, ' ');
  std::string out = "{" + member + (indent < 0 ? "\"pages\":[" : "\"pages\": [");
  const auto too_large = [] {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Text JSON exceeds output byte limit"};
  };
  bool first = true;
  for (const auto& source : pages) {
    const auto& page = layout(source);
    // Even with empty strings and single-digit numbers, glyph fields cost
    // over 160 bytes, with at least ten members at indentation depth eleven.
    // Check that lower bound before creating a potentially huge object tree.
    const auto minimum = 160 + 110 * pad;
    std::size_t remaining =
        limits.max_decompressed_bytes - std::min(out.size(), limits.max_decompressed_bytes);
    for (const auto& block : page.blocks) {
      for (const auto& line : block.lines) {
        for (const auto& word : line.words) {
          if (word.glyphs.size() > remaining / minimum) {
            return too_large();
          }
          remaining -= word.glyphs.size() * minimum;
        }
      }
    }
    auto encoded = core::write_json(page_json(page), indent, limits);
    if (!encoded) {
      return encoded.error();
    }
    if (!first) {
      out += ',';
    }
    first = false;
    out += newline;
    // Rebase the page writer's indentation beneath the root and pages array.
    std::string_view rest = encoded.value();
    while (!rest.empty()) {
      const auto pos = rest.find('\n');
      const auto n = pos == rest.npos ? rest.size() : pos + 1;
      if (out.size() > limits.max_decompressed_bytes ||
          n + 2 * pad > limits.max_decompressed_bytes - out.size()) {
        return too_large();
      }
      out.append(2 * pad, ' ');
      out.append(rest.substr(0, n));
      rest.remove_prefix(n);
    }
  }
  if (!first) {
    out += member;
  }
  out += indent < 0 ? "]}" : "]\n}";
  if (out.size() > limits.max_decompressed_bytes) {
    return too_large();
  }
  return out;
}

Result<std::string> format_document(const doc::Document& document,
                                    std::span<const std::size_t> indices, ExtractOptions opts,
                                    std::string (*format)(const PageLayout&)) {
  auto pages = TextExtractor{}.extract_document(document, indices, opts);
  if (!pages) {
    return pages.error();
  }
  std::string out;
  for (const auto& page : pages.value()) {
    if (!out.empty()) {
      out += "\n\n";
    }
    out += format(analyze_layout(page));
  }
  return out;
}

}  // namespace

PageLayout analyze_layout(const PageText& page) {
  PageLayout layout{page.page_index, page.page_width, page.page_height, {}};
  struct Orientation {
    Point axis;
    std::vector<Position> positions;
  };
  std::vector<Orientation> groups;
  std::map<std::pair<int, bool>, std::size_t> lookup;
  for (const auto& glyph : page.glyphs) {
    const auto axis = writing_direction(glyph);
    if (!std::isfinite(axis.x) || !std::isfinite(axis.y)) {
      continue;
    }
    const int degrees =
        static_cast<int>(std::round(std::atan2(axis.y, axis.x) * 180 / std::numbers::pi));
    const auto key = std::pair{(degrees + 360) % 360, glyph.is_vertical};
    auto [it, inserted] = lookup.try_emplace(key, groups.size());
    if (inserted) {
      groups.push_back({axis, {}});
    }
    auto& group = groups[it->second];
    const auto pos = project(glyph, group.axis);
    if (std::isfinite(pos.x) && std::isfinite(pos.y) && std::isfinite(pos.end) &&
        std::isfinite(pos.em)) {
      group.positions.push_back(pos);
    }
  }
  for (auto& group : groups) {
    auto rows = cluster(group.positions, group.axis);
    const double em = body_size(rows);
    const double width =
        std::abs(group.axis.x) * page.page_width + std::abs(group.axis.y) * page.page_height;
    auto pieces = regions(rows, width, em);
    reading_order(pieces, layout.blocks, em);
  }
  return layout;
}

std::string format_plain_text(const PageLayout& page) {
  std::string out;
  for (const auto& block : page.blocks) {
    for (const auto& line : block.lines) {
      if (!out.empty()) {
        out += '\n';
      }
      out += line.text;
    }
  }
  return out;
}

std::string format_markdown(const PageLayout& page) {
  std::string out;
  bool list = false;
  for (const auto& block : page.blocks) {
    const bool item = block.kind == BlockKind::ListItem;
    if (!out.empty()) {
      out += list && item ? "\n" : "\n\n";
    }
    list = item;
    if (block.table) {
      markdown_table(out, *block.table);
      continue;
    }
    if (block.kind == BlockKind::Heading) {
      out.append(static_cast<std::size_t>(std::clamp(block.heading_level, 1, 3)), '#');
      out += ' ';
    }
    for (std::size_t i = 0; i < block.lines.size(); ++i) {
      std::string_view text = block.lines[i].text;
      if (i && !detail::adjacent_cjk(block.lines[i - 1].text, text)) {
        out += ' ';
      }
      if (!i && item) {
        const auto marker = list_marker(text);
        if (marker.numbered) {
          out += text.substr(0, marker.length - 1);
          out += ". ";
        } else {
          out += "- ";
        }
        text.remove_prefix(marker.length);
        while (text.starts_with(' ')) {
          text.remove_prefix(1);
        }
      }
      out += text;
    }
  }
  return out;
}

Result<std::string> format_text_json(std::span<const PageLayout> pages, int indent) {
  return write_pages(pages, [](const PageLayout& page) -> const auto& { return page; }, indent);
}

Result<std::string> extract_text(const doc::Document& document,
                                 std::span<const std::size_t> page_indices, ExtractOptions opts) {
  return format_document(document, page_indices, opts, format_plain_text);
}

Result<std::string> extract_markdown(const doc::Document& document,
                                     std::span<const std::size_t> page_indices,
                                     ExtractOptions opts) {
  return format_document(document, page_indices, opts, format_markdown);
}

Result<std::string> extract_text_json(const doc::Document& document,
                                      std::span<const std::size_t> page_indices,
                                      ExtractOptions opts, int indent) {
  auto pages = TextExtractor{}.extract_document(document, page_indices, opts);
  if (!pages) {
    return pages.error();
  }
  return write_pages(pages.value(), analyze_layout, indent, document.limits());
}

}  // namespace vellum::content
