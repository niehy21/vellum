#pragma once

#include <cmath>
#include <span>
#include <utility>

#include "vellum/content/extractor.hpp"
#include "vellum/content/font.hpp"
#include "vellum/doc/pages.hpp"

namespace vellum::content::detail {

// Combine translation to the crop origin, clockwise page rotation and Y flip.
// Integer coefficients keep axis-aligned page edges exact at all four angles.
inline Matrix3x2 visual_transform(doc::PageBox box, int rotation) {
  switch (rotation) {
    case 90:
      return {0, 1, 1, 0, -box.y0, -box.x0};
    case 180:
      return {-1, 0, 0, 1, box.x1, -box.y0};
    case 270:
      return {0, -1, -1, 0, box.y1, box.x1};
    default:
      return {1, 0, 0, -1, -box.x0, box.y1};
  }
}

inline Rect glyph_box(const PdfFont& font, const DecodedGlyph& code, const Matrix3x2& trm) {
  const auto& metrics = font.metrics();
  if (auto box = font.type3_box(code.char_code)) {
    return Matrix3x2::multiply(metrics.font_matrix, trm).transform_rect(*box);
  }
  // M9 already normalizes widths and vertical metrics to em units. In WMode 1
  // v1 points FROM the horizontal origin TO the vertical writing origin.
  const auto v1 = metrics.vertical_mode ? font.vertical_origin_em(code.cid) : Point{};
  const bool valid = metrics.ascent_em > metrics.descent_em;
  const double top = valid ? metrics.ascent_em : .8;
  const double bottom = valid ? metrics.descent_em : -.2;
  return trm.transform_rect({-v1.x, bottom - v1.y, code.width_em - v1.x, top - v1.y});
}

inline Error invalid_geometry() {
  return {ErrorCode::SyntaxError, 0, "Non-finite text geometry"};
}

inline Result<FontCache::Font> selected_font(FontCache& fonts, const InterpreterState& state) {
  const auto& ts = state.graphics.text_state;
  return ts.font.is_null() ? fonts.get(*state.resources, ts.font_name) : fonts.get_object(ts.font);
}

inline std::span<const cos::CosObject> show_items(const ContentOp& op) {
  if (op.op == "TJ") {
    return op.operands.front().as_array()->elements;
  }
  return std::span(op.operands).last(1);
}

// Extraction, redaction and rendering share both boxes and advances. A visitor
// receives the source item and byte offset, plus the pre-Tz displacement (TJ
// adjustments are themselves subject to Tz). Include hidden and clipped text.
template <typename Visit>
Result<Point> position_text(const PdfFont& font, const ContentOp& op, const InterpreterState& state,
                            Matrix3x2 visual, Visit visit) {
  const auto& ts = state.graphics.text_state;
  const auto& metrics = font.metrics();
  const bool vertical = metrics.vertical_mode;
  const double th = ts.horizontal_scale / 100;
  const double scale = vertical ? 1 : th;
  // ISO 32000-2 §9.4.4, PDF row vectors. Translations between successive
  // codes are in text space, before Tm, so only Trm's last row changes.
  const auto tm =
      Matrix3x2::multiply(state.text.text_matrix, Matrix3x2::multiply(state.graphics.ctm, visual));
  const auto trm0 = Matrix3x2::multiply({ts.font_size * th, 0, 0, ts.font_size, 0, ts.rise}, tm);
  const Point axis = vertical ? Point{tm.c, tm.d} : Point{tm.a, tm.b};
  const double length = std::hypot(axis.x, axis.y);
  const double em = std::abs(ts.font_size * scale) * length;
  const double em_height = std::hypot(trm0.c, trm0.d);
  const double space_width = std::abs(metrics.space_width_em) * em;

  const auto items = show_items(op);
  double offset = 0;
  for (std::size_t i = 0; i < items.size(); ++i) {
    const auto& item = items[i];
    if (auto adjustment = item.as_number()) {
      offset -= *adjustment / 1000 * ts.font_size * scale;
      continue;
    }
    auto decoded = font.decode_string_checked(item.as_string()->bytes);
    if (!decoded) {
      return decoded.error();
    }
    std::size_t byte = 0;
    for (const auto& code : decoded.value()) {
      const double width = vertical ? code.vy_em : code.width_em;
      const double distance = width * ts.font_size;
      const double displacement = distance + ts.char_space + (code.is_space ? ts.word_space : 0);
      auto trm = trm0;
      trm.e += offset * axis.x;
      trm.f += offset * axis.y;
      TextGlyph glyph;
      glyph.baseline_origin = {trm.e, trm.f};
      glyph.bbox = glyph_box(font, code, trm);
      glyph.font_size = em_height;
      glyph.is_bold = metrics.is_bold;
      glyph.is_italic = metrics.is_italic;
      glyph.is_vertical = vertical;
      glyph.render_mode = ts.render_mode;
      const double sign = std::copysign(1.0, distance * scale);
      if (length > 0) {
        glyph.direction = {sign * axis.x / length, sign * axis.y / length};
      }
      glyph.space_width = space_width;
      glyph.advance = std::abs(width) * em;
      glyph.char_spacing = sign * ts.char_space * scale * length;
      auto status = visit(std::move(glyph), code, i, byte, displacement);
      if (!status) {
        return status.error();
      }
      byte += code.byte_length;
      // Hidden and clipped codes still position subsequent visible text.
      offset += displacement * scale;
    }
  }
  if (!std::isfinite(offset)) {
    return invalid_geometry();
  }
  return vertical ? Point{0, offset} : Point{offset, 0};
}

}  // namespace vellum::content::detail
