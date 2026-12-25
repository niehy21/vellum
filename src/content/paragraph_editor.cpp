#include "paragraph_editor.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include "text_position.hpp"
#include "word_boundary.hpp"

namespace vellum::content {

Matrix3x2 detail::reading_axes(const EditablePageObject& item) {
  const auto x = item.direction;
  const auto y = item.line_direction == Point{} ? Point{-x.y, x.x} : item.line_direction;
  return x == Point{} ? Matrix3x2{} : Matrix3x2{x.x, x.y, y.x, y.y, 0, 0};
}

namespace {

using Alignment = ParagraphAlignment;
using cos::CosObject;
constexpr auto real = CosObject::make_real;
constexpr auto integer = CosObject::make_int;

double alignment_fraction(Alignment alignment) {
  return alignment == Alignment::Left ? 0. : alignment == Alignment::Right ? 1. : .5;
}

bool same_style(const EditablePageObject& a, const EditablePageObject& b) {
  return b.kind == PageObjectKind::Text && b.form_path == a.form_path &&
         b.font_name == a.font_name && b.color_rgb == a.color_rgb &&
         std::abs(a.font_size - b.font_size) <= .005 * a.font_size &&
         std::hypot(a.direction.x - b.direction.x, a.direction.y - b.direction.y) < .005 &&
         std::hypot(a.line_direction.x - b.line_direction.x,
                    a.line_direction.y - b.line_direction.y) < .005;
}

bool word_separator(std::string_view before, std::string_view after) {
  return !before.empty() && !after.empty() && !before.ends_with(' ') && !after.starts_with(' ') &&
         !before.ends_with('-') && !detail::cjk(before, true) && !detail::cjk(after, false);
}

// Some producers use one show per glyph, others one per word or line.
// Coalesce fragments before comparing alignment, excluding neighbouring
// columns even if they happen to have identical baselines and typefaces.
struct VisualLine {
  const EditablePageObject& first;
  std::size_t count = 1;
  Rect visual;
  Rect bounds;
  double baseline;
  std::string text;
};

VisualLine read_line(std::span<const EditablePageObject> objects) {
  const auto& first = objects.front();
  const auto frame = detail::reading_axes(first).invert().value_or(Matrix3x2{});
  const auto bounds = [&](const EditablePageObject& item) {
    return item.reading_bbox.empty() ? frame.transform_rect(item.visual_bbox) : item.reading_bbox;
  };
  VisualLine line{first,
                  1,
                  first.visual_bbox,
                  bounds(first),
                  frame.transform_point(first.baseline_origin).y,
                  first.text};
  if (first.paragraph_line) {
    return line;
  }
  for (const auto& item : objects.subspan(1)) {
    if (item.paragraph_line || !same_style(first, item) ||
        std::abs(frame.transform_point(item.baseline_origin).y - line.baseline) >
            .1 * first.font_size) {
      break;
    }
    auto box = bounds(item);
    const double gap = box.x0 - line.bounds.x1;
    if (gap < -.25 * first.font_size || gap > 1.2 * first.font_size) {
      break;
    }
    if (gap > .12 * first.font_size && word_separator(line.text, item.text)) {
      line.text += ' ';
    }
    ++line.count;
    line.visual = line.visual.union_with(item.visual_bbox);
    line.bounds = line.bounds.union_with(box);
    line.text += item.text;
  }
  return line;
}

struct Block {
  const EditablePageObject& first;
  EditableParagraph paragraph;
  Rect anchor;
  double baseline = 0;
  std::size_t line_count = 0;
  unsigned candidates = 7;  // Left, center and right are initially possible.

  Block(const VisualLine& line, std::size_t id) : first(line.first), anchor(line.bounds) {
    paragraph.id = id;
    paragraph.font_name = first.font_name;
    paragraph.font_size = first.font_size;
    paragraph.color_rgb = first.color_rgb;
    paragraph.leading =
        first.leading > 0 && std::isfinite(first.leading) ? first.leading : 1.2 * first.font_size;
    if (const auto& hint = first.paragraph_line) {
      paragraph.alignment = hint->alignment;
      paragraph.leading = hint->leading_em * first.font_size;
      const double width = hint->width_em * first.font_size;
      const double height = hint->height_em * first.font_size;
      const double left =
          anchor.x0 - (width - anchor.width()) * alignment_fraction(hint->alignment);
      const double top = anchor.y0 - std::max(0, hint->separator) * paragraph.leading;
      if (std::isfinite(left + width) && std::isfinite(top + height)) {
        paragraph.reading_bbox = {left, top, left + width, top + height};
        paragraph.visual_bbox = detail::reading_axes(first).transform_rect(paragraph.reading_bbox);
      }
    }
  }

  bool accepts(const VisualLine& next) {
    const auto& item = next.first;
    if (!same_style(first, item) || item.id != first.id + paragraph.object_ids.size()) {
      return false;
    }
    const auto count = paragraph.object_ids.size();
    if (first.paragraph_line || item.paragraph_line) {
      return first.paragraph_line && item.paragraph_line &&
             item.paragraph_line->index == first.paragraph_line->index + count &&
             item.op_index == first.op_index + 3 * count;
    }
    const double em = first.font_size;
    const double gap = next.baseline - baseline;
    const double tolerance = std::max(.05, .1 * em);
    const bool explicit_leading = first.leading > 0 && std::abs(gap - first.leading) <= tolerance;
    if (gap < .68 * em || (gap > 1.95 * em && !explicit_leading) ||
        (line_count > 1 && std::abs(gap - paragraph.leading) > tolerance)) {
      return false;
    }
    const auto box = next.bounds;
    unsigned matches = 0;
    if (std::abs(anchor.x0 - box.x0) <= tolerance) {
      matches |= 1;
    }
    if (std::abs(anchor.x0 + anchor.x1 - box.x0 - box.x1) <= 2 * tolerance) {
      matches |= 2;
    }
    if (std::abs(anchor.x1 - box.x1) <= tolerance) {
      matches |= 4;
    }
    if (!(matches & candidates)) {
      return false;
    }
    if (line_count == 1) {
      paragraph.leading = gap;
    }
    candidates &= matches;
    paragraph.alignment = (candidates & 1U)   ? Alignment::Left
                          : (candidates & 2U) ? Alignment::Center
                                              : Alignment::Right;
    return true;
  }

  void append(const VisualLine& line) {
    auto& text = paragraph.text;
    if (const auto& hint = line.first.paragraph_line) {
      const auto n = (line_count == 0 && hint->index != 0) ? 0 : hint->separator;
      text.append(static_cast<std::size_t>(std::abs(n)), n < 0 ? ' ' : '\n');
      text += line.text;
      text.append(hint->trailing_breaks, '\n');
    } else {
      if (word_separator(text, line.text)) {
        text += ' ';
      }
      text += line.text;
    }
    paragraph.visual_bbox = paragraph.visual_bbox.union_with(line.visual);
    paragraph.reading_bbox = paragraph.reading_bbox.union_with(line.bounds);
    for (std::size_t i = 0; i < line.count; ++i) {
      paragraph.object_ids.push_back(line.first.id + i);
    }
    baseline = line.baseline;
    ++line_count;
  }
};

}  // namespace

std::vector<EditableParagraph> group_page_paragraphs(std::span<const EditablePageObject> objects) {
  std::vector<EditableParagraph> result;
  std::optional<Block> block;
  while (!objects.empty()) {
    if (objects.front().kind != PageObjectKind::Text) {
      block.reset();
      objects = objects.subspan(1);
      continue;
    }
    const auto line = read_line(objects);
    if (!block || !block->accepts(line)) {
      if (block) {
        result.push_back(std::move(block->paragraph));
      }
      block.emplace(line, result.size());
    }
    block->append(line);
    objects = objects.subspan(line.count);
    if (objects.empty() || objects.front().kind != PageObjectKind::Text) {
      result.push_back(std::move(block->paragraph));
      block.reset();
    }
  }
  return result;
}

Result<std::vector<EditableParagraph>> list_page_paragraphs(const doc::Document& doc,
                                                            std::size_t page_index) {
  auto objects = list_page_objects(doc, page_index);
  if (!objects) {
    return objects.error();
  }
  return group_page_paragraphs(objects.value());
}

namespace detail {

std::optional<ParagraphLine> paragraph_hint(const ContentOp& op) {
  if (op.operands.size() != 2 || !op.operands[0].as_name() ||
      op.operands[0].as_name()->value != "VellumLine") {
    return {};
  }
  const auto* props = op.operands[1].as_dict();
  if (!props) {
    return {};
  }
  const auto number = [&](std::string_view key) {
    const auto* value = props->get(key);
    return value ? value->as_number().value_or(0.) : 0.;
  };
  const double width = number("W"), height = number("H"), leading = number("L");
  const auto alignment = props->get_int("A").value_or(0);
  const auto index = props->get_int("I").value_or(-1);
  const auto separator = props->get_int("B").value_or(0);
  const auto trailing = props->get_int("E").value_or(0);
  if (!(width > 0 && height > 0 && leading > 0 && std::isfinite(width + height + leading)) ||
      alignment < 0 || alignment > 2 || index < 0 || separator <= std::numeric_limits<int>::min() ||
      separator > std::numeric_limits<int>::max() || trailing < 0 ||
      trailing > std::numeric_limits<int>::max()) {
    return {};
  }
  return ParagraphLine{width,
                       height,
                       leading,
                       static_cast<Alignment>(alignment),
                       static_cast<std::size_t>(index),
                       op.begin_offset,
                       static_cast<int>(separator),
                       static_cast<std::size_t>(trailing)};
}

namespace {

struct Row {
  std::size_t begin;
  std::size_t end;
  double width;
  std::size_t y;
  int separator;
};

// UAX #14 opportunities needed for mixed Western and East Asian text.
// Combining marks, variation selectors and joiners stay with their base.
bool continuation(std::string_view s) {
  return (s >= "\u0300" && s < "\u0370") || (s >= "\ufe00" && s < "\ufe10") ||
         (s >= "\U000e0100" && s < "\U000e01f0") || s == "\u200d" || s == "\u3099" || s == "\u309a";
}

bool opportunity(std::string_view before, std::string_view after) {
  if (continuation(after) || before == "\u200d" || before == "\u00a0" || after == "\u00a0") {
    return false;
  }
  if (before == "-" || before == "\u2010") {
    return true;
  }
  if (!cjk(before, true) && !cjk(after, false)) {
    return false;
  }
  constexpr std::string_view opening = "([{‘“（［｛《〈「『【〔";
  constexpr std::string_view closing = ")]},.:;!?、。，．？！：；’”）］｝》〉」』】〕ー";
  return opening.find(before) == std::string_view::npos &&
         closing.find(after) == std::string_view::npos;
}

Error bad_geometry() {
  return {ErrorCode::SyntaxError, 0, "Invalid paragraph geometry"};
}

// Preserve lengths along the original axes, even for a sheared or rotated
// text matrix. Projecting the page-aligned bounding box back onto these axes
// on every edit would progressively enlarge the paragraph.
Rect fitted_bounds(const ParagraphPaint& paint, const Matrix3x2& inverse) {
  const auto old = paint.paragraph.reading_bbox;
  const auto original = paint.paragraph.visual_bbox;
  const auto box = paint.box;
  if (old.empty()) {
    return inverse.transform_rect(box);
  }
  if (box.width() == original.width() && box.height() == original.height()) {
    const auto delta = inverse.transform_point(box.x0 - original.x0, box.y0 - original.y0);
    return {old.x0 + delta.x, old.y0 + delta.y, old.x1 + delta.x, old.y1 + delta.y};
  }
  const auto a = std::abs(paint.axes.a), b = std::abs(paint.axes.b);
  const auto c = std::abs(paint.axes.c), d = std::abs(paint.axes.d);
  const double determinant = a * d - b * c;
  double width = 0, height = 0;
  if (std::abs(determinant) > 1e-8) {
    width = (d * box.width() - c * box.height()) / determinant;
    height = (a * box.height() - b * box.width()) / determinant;
  }
  // A 45-degree rotation has no unique inverse for the box dimensions.
  // Keep the original aspect ratio when the requested bounds have no
  // positive solution, fitting the result inside the new visual bounds.
  if (!(width > 0 && height > 0)) {
    const auto extent = paint.axes.transform_rect(old);
    const double scale = std::min(box.width() / extent.width(), box.height() / extent.height());
    width = old.width() * scale;
    height = old.height() * scale;
  }
  const auto center = inverse.transform_point(box.x0 + box.width() / 2, box.y0 + box.height() / 2);
  return {center.x - width / 2, center.y - height / 2, center.x + width / 2, center.y + height / 2};
}

struct Wrapper {
  std::span<const DecodedGlyph> glyphs;
  const ParagraphPaint& paint;
  double width;
  std::vector<Row> rows{};
  std::size_t y = 0;

  double advance(const DecodedGlyph& glyph) const {
    const double em = paint.font.metrics().vertical_mode ? std::abs(glyph.vy_em)
                                                         : glyph.width_em * paint.horizontal_scale;
    return em * paint.size;
  }

  Result<void> wrap(std::size_t begin, std::size_t end, int separator) {
    // Only interior spaces may become a separator. In particular, a
    // trailing run of spaces has no next word to own that separator.
    auto last_word = end;
    while (last_word > begin && glyphs[last_word - 1].utf8 == " ") {
      --last_word;
    }
    // Keep the last legal boundary and its exact advance. If a Western
    // word exceeds a whole line, split it at a cluster boundary.
    while (begin < end) {
      if (y >= paint.max_lines) {
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many paragraph lines"};
      }
      std::size_t stop = begin, next = begin, cluster = begin, i = begin;
      double used = 0, kept = 0, cluster_width = 0;
      for (; i < end; ++i) {
        const auto& glyph = glyphs[i];
        if (i > begin && !continuation(glyph.utf8) && glyphs[i - 1].utf8 != "\u200d") {
          cluster = i;
          cluster_width = used;
        }
        if (i > begin && i < last_word && glyph.utf8 == " ") {
          if (glyphs[i - 1].utf8 != " ") {
            stop = i;
            kept = used;
          }
          next = i + 1;
        } else if (i > begin && glyphs[i - 1].utf8 != " " &&
                   opportunity(glyphs[i - 1].utf8, glyph.utf8)) {
          stop = next = i;
          kept = used;
        }
        const auto new_width = used + advance(glyph);
        if (!std::isfinite(new_width)) {
          return bad_geometry();
        }
        if (new_width > width + 1e-8) {
          break;
        }
        used = new_width;
      }
      if (i != end && cluster == begin) {
        return Error{ErrorCode::SyntaxError, 0, "The paragraph is too narrow for this font size"};
      }
      if (i == end) {
        stop = next = i;
        kept = used;
      } else if (stop == begin) {
        stop = next = cluster;
        kept = cluster_width;
      }
      while (next < last_word && glyphs[next].utf8 == " ") {
        ++next;
      }
      rows.push_back({begin, stop, kept, y++, separator});
      separator = -static_cast<int>(next - stop);
      begin = next;
    }
    return {};
  }
};

}  // namespace

Result<std::vector<ContentOp>> reflow(const ParagraphPaint& paint) {
  auto decoded = paint.font.decode_string_checked(paint.raw);
  if (!decoded) {
    return decoded.error();
  }
  const auto& glyphs = decoded.value();
  const auto inverse = paint.axes.invert();
  if (!inverse || !std::isfinite(paint.horizontal_scale) || paint.horizontal_scale <= 0) {
    return bad_geometry();
  }
  const auto box = fitted_bounds(paint, *inverse);
  if (box.empty() || !std::isfinite(box.width()) || !std::isfinite(box.height())) {
    return bad_geometry();
  }

  // Font encoding consumes only printable runs. Match back to the UTF-8
  // source so no newline, including a blank line, is ever encoded as a CID.
  Wrapper wrapper{glyphs, paint, box.width()};
  auto text = paint.text;
  int breaks = 0;
  std::size_t i = 0;
  while (!text.empty()) {
    if (text.front() == '\n') {
      text.remove_prefix(1);
      if (breaks == std::numeric_limits<int>::max() || wrapper.y >= paint.max_lines) {
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many paragraph lines"};
      }
      ++breaks;
      if (breaks > 1 || wrapper.rows.empty()) {
        ++wrapper.y;
      }
      continue;
    }
    const auto begin = i;
    while (!text.empty() && text.front() != '\n') {
      if (i == glyphs.size() || glyphs[i].utf8.empty() || !text.starts_with(glyphs[i].utf8)) {
        return Error{ErrorCode::NotImplemented, 0,
                     "The selected font cannot display all characters"};
      }
      text.remove_prefix(glyphs[i++].utf8.size());
    }
    if (auto result = wrapper.wrap(begin, i, breaks); !result) {
      return result.error();
    }
    breaks = 0;
  }
  std::vector<ContentOp> ops;
  if (wrapper.rows.empty()) {
    return ops;
  }
  const double leading = paint.paragraph.leading * paint.size / paint.paragraph.font_size;
  const bool vertical = paint.font.metrics().vertical_mode;
  const Matrix3x2 axes = vertical ? Matrix3x2{0, -paint.horizontal_scale, -1, 0, 0, 0}
                                  : Matrix3x2{paint.horizontal_scale, 0, 0, -1, 0, 0};
  const auto cell = glyph_box(paint.font, glyphs.front(),
                              Matrix3x2::multiply(Matrix3x2::scale(paint.size, paint.size), axes));
  const double height = std::max(
      box.height(),
      cell.height() +
          static_cast<double>(wrapper.rows.back().y + static_cast<std::size_t>(breaks)) * leading);
  if (!std::isfinite(height) || !(leading > 0) || !std::isfinite(leading)) {
    return bad_geometry();
  }
  const auto to_local = Matrix3x2::multiply(paint.axes, paint.visual_to_local);
  const auto align = paint.paragraph.alignment;
  std::size_t offset = 0, glyph_index = 0;
  for (std::size_t row_index = 0; row_index < wrapper.rows.size(); ++row_index) {
    const auto& row = wrapper.rows[row_index];
    while (glyph_index < row.begin) {
      offset += glyphs[glyph_index++].byte_length;
    }
    const auto start = offset;
    while (glyph_index < row.end) {
      offset += glyphs[glyph_index++].byte_length;
    }
    auto position = axes;
    position.e = box.x0 + (box.width() - row.width) * alignment_fraction(align) - cell.x0;
    position.f = box.y0 + static_cast<double>(row.y) * leading - cell.y0;
    const auto m = Matrix3x2::multiply(position, to_local);
    if (!m.invert()) {
      return bad_geometry();
    }
    // DP is a nonpainting marked-content point. It preserves box dimensions
    // and hard vs soft wraps across save/reopen without altering extraction.
    cos::CosDict hint;
    hint.set("W", real(box.width() / paint.size));
    hint.set("H", real(height / paint.size));
    hint.set("L", real(leading / paint.size));
    hint.set("A", integer(static_cast<int>(align)));
    hint.set("I", integer(static_cast<std::int64_t>(row_index)));
    hint.set("B", integer(row.separator));
    if (row_index + 1 == wrapper.rows.size() && breaks) {
      hint.set("E", integer(breaks));
    }
    ops.push_back(
        {"DP", {CosObject::make_name("VellumLine"), CosObject::make_dict(std::move(hint))}, {}});
    ops.push_back({"Tm", {real(m.a), real(m.b), real(m.c), real(m.d), real(m.e), real(m.f)}, {}});
    ops.push_back(
        {"Tj",
         {CosObject::make_string(std::string(paint.raw.substr(start, offset - start)), true)},
         {}});
  }
  return ops;
}

}  // namespace detail
}  // namespace vellum::content
