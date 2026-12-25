#include "raster_glyph.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <string_view>
#include <utility>

#include "glyph_contour.hpp"

namespace vellum::render::detail {
namespace {

// Original single-line lettering. Each pair is a pen position (x from
// 0 to 8, y from 0 to c in hexadecimal). Space lifts the pen. Baseline 2,
// x-height 8, cap height b. The PDF supplies the advance and placement.
constexpr std::string_view strokes[] = {
    "",                                     // space
    "4b45 4342",                            // !
    "2b28 6b68",                            // "
    "3b12 7b52 0979 1585",                  // #
    "8a6b2b0a0927678684622213 4c41",        // $
    "028b 1b3b39191b 5373725253",           // %
    "8228192b4b695827040322426588",         // &
    "4b38",                                 // '
    "6c4937254260",                         // (
    "2c4957454220",                         // )
    "4a44 1876 1678",                       // *
    "4943 0686",                            // +
    "435231",                               // ,
    "1686",                                 // -
    "4342",                                 // .
    "018c",                                 // /
    "2b6b8984622204092b 1479",              // 0
    "194b42 2282",                          // 1
    "092b6b89870282",                       // 2
    "0b8b47678684622203",                   // 3
    "626b0585",                             // 4
    "8b0b07678684622203",                   // 5
    "7a5b2b090422628486672707",             // 6
    "0b8b32",                               // 7
    "2b6b8987672707092b 2706042262848667",  // 8
    "136284896b2b0907276789",               // 9
    "4948 4443",                            // :
    "4948 445332",                          // ;
    "8a0682",                               // <
    "1888 1484",                            // =
    "0a8602",                               // >
    "092b6b89884745 4342",                  // ?
    "68643625274867657485896b2b09032262",   // @
    "024b82 1575",                          // A
    "020b6b89876707 6786836202",            // B
    "8a6b2b0904226283",                     // C
    "020b5b89845202",                       // D
    "8b0b0282 0767",                        // E
    "020b8b 0767",                          // F
    "8a6b2b09042262838555",                 // G
    "0b02 8b82 0787",                       // H
    "1b7b 4b42 1272",                       // I
    "2b7b73622203",                         // J
    "0b02 8b05 3782",                       // K
    "0b0282",                               // L
    "020b468b82",                           // M
    "020b828b",                             // N
    "2b6b8984622204092b",                   // O
    "020b6b89876707",                       // P
    "2b6b8984622204092b 5481",              // Q
    "020b6b89876707 4782",                  // R
    "8a6b2b090727678584622203",             // S
    "0b8b 4b42",                            // T
    "0b042262848b",                         // U
    "0b428b",                               // V
    "0b2246628b",                           // W
    "0b82 028b",                            // X
    "0b468b 4642",                          // Y
    "0b8b0282",                             // Z
    "7c2c2070",                             // [
    "0c81",                                 // backslash
    "1c6c6010",                             // ]
    "074b87",                               // ^
    "0080",                                 // _
    "3b59",                                 // `
    "1728688782 8666260513226284",          // a
    "0b02 0628688783622204",                // b
    "8768280703226283",                     // c
    "8b82 8668280703226284",                // d
    "05858768280703226283",                 // e
    "32395b7b 0878",                        // f
    "8881602011 8668280703226284",          // g
    "0b02 0628688782",                      // h
    "4b4a 4842",                            // i
    "6b6a 68614020",                        // j
    "0b02 7804 4582",                       // k
    "3b3362",                               // l
    "0802 0728384742 4768788782",           // m
    "0802 0628688782",                      // n
    "286887836222030728",                   // o
    "0800 0628688783622204",                // p
    "8880 8668280703226284",                // q
    "0802 05276888",                        // r
    "8768280706256584622203",               // s
    "3b336282 0878",                        // t
    "0803226284 8882",                      // u
    "084288",                               // v
    "0822456288",                           // w
    "0882 0288",                            // x
    "084288 42412000",                      // y
    "08880282",                             // z
    "7c4a4716444370",                       // {
    "4c40",                                 // |
    "1c4a4776444310",                       // }
    "0627476586",                           // ~
};
static_assert(std::size(strokes) == 0x7f - 0x20);

}  // namespace

Result<GlyphPaths> lettering(const DrawGlyphRun& run, const PositionedGlyph& glyph, double scale,
                             const SecurityLimits& limits) {
  // Short /ToUnicode expansions (e.g. "ffi" in a face without ligatures)
  // share a single PDF origin and advance. Fit their strokes into that slot.
  std::string_view text = glyph.utf8;
  if (text.empty() || text.size() > 16 ||
      !std::ranges::all_of(text, [](char c) { return c >= ' ' && c <= '~'; })) {
    text = "?";
  }
  const auto& m = run.text_matrix;
  const auto em = run.font_size * std::hypot(m.a, m.b);
  const double width = glyph.advance > 0 && em > 0 ? std::clamp(glyph.advance / em, .18, 1.2) : .6;
  const double weight = run.is_bold ? .115 : .08;
  const double side = std::min(width * .26, weight * .5 + .045);

  Polylines paths;
  double offset = 0;
  for (const char ch : text) {
    const auto design = strokes[ch - ' '];
    for (std::size_t i = 0; i < design.size();) {
      auto& line = paths.emplace_back();
      while (i < design.size() && design[i] != ' ') {
        const auto x = design[i++] - '0';
        const char digit = design[i++];
        const auto y = digit <= '9' ? digit - '0' : digit - 'a' + 10;
        line.points.push_back({offset + side + (width - 2 * side) * x / 8, .08 * (y - 2)});
      }
      ++i;
      line.closed = line.points.front() == line.points.back();
    }
    offset += width;
  }
  const auto place = [&](Polylines& lines) {
    for (auto& line : lines) {
      for (auto& p : line.points) {
        const double x = run.font_size *
                         (p.x / static_cast<double>(text.size()) + (run.is_italic ? .18 * p.y : 0));
        const double y = run.font_size * p.y;
        p = {glyph.origin.x + m.a * x + m.c * y, glyph.origin.y + m.b * x + m.d * y};
      }
    }
  };
  GlyphPaths result;
  if (run.render_mode != 1) {
    StrokeStyle pen;
    pen.line_width = weight;
    pen.cap = LineCap::Round;
    pen.join = LineJoin::Round;
    const auto device_em = scale * std::max(em, run.font_size * std::hypot(m.c, m.d));
    auto outline = stroke_outline(paths, pen, device_em, limits);
    if (!outline) {
      return outline.error();
    }
    result.contours = std::move(outline).value();
    place(result.contours);
  }
  if ((run.render_mode & 3) == 1 || (run.render_mode & 3) == 2) {
    // Stroke the original pen trajectory, avoiding interior edges where
    // the polygons of the filled letter overlap.
    place(paths);
    result.centerlines = std::move(paths);
  }
  return result;
}

namespace {

constexpr std::uint32_t max_side = 96;

std::uintptr_t font_id(const DrawGlyphRun& run) {
  return run.vector_font ? reinterpret_cast<std::uintptr_t>(run.vector_font.get())
                         : reinterpret_cast<std::uintptr_t>(run.truetype.get());
}

Result<Polylines> contours(const content::VectorOutline& outline, const Matrix3x2& m, double scale,
                           const SecurityLimits& limits) {
  using Kind = PathSegment::Kind;
  using Op = content::OutlineOp::Kind;
  Path path;
  path.segments.reserve(outline.ops.size());
  Point current{};
  for (const auto& op : outline.ops) {
    const auto end = m.transform_point(op.p);
    switch (op.kind) {
      case Op::MoveTo:
        path.segments.push_back({Kind::MoveTo, end});
        break;
      case Op::LineTo:
        path.segments.push_back({Kind::LineTo, end});
        break;
      case Op::QuadTo: {
        // Exact degree elevation shares the bounded cubic subdivision.
        const auto control = m.transform_point(op.c1);
        const auto toward_control = [&](Point p) {
          return Point{std::lerp(p.x, control.x, 2. / 3), std::lerp(p.y, control.y, 2. / 3)};
        };
        path.segments.push_back({Kind::CubicTo, toward_control(current), toward_control(end), end});
        break;
      }
      case Op::CubicTo:
        path.segments.push_back(
            {Kind::CubicTo, m.transform_point(op.c1), m.transform_point(op.c2), end});
        break;
      case Op::Close:
        path.segments.push_back({Kind::Close});
        break;
    }
    current = end;
  }
  return flatten(path, scale, limits);
}

}  // namespace

GlyphCache::GlyphCache(double scale, bool aa, const SecurityLimits& limits,
                       std::atomic_size_t& crossings_left)
    : scale_(scale),
      limits_(limits),
      scan_(0, max_side, 0, max_side, 1., aa, crossings_left),
      entry_limit_(std::min<std::size_t>(2048, limits.max_container_elements)),
      byte_limit_(std::min<std::size_t>(4 * 1024 * 1024, limits.max_decompressed_bytes / 2)) {}

Result<const content::VectorOutline*> GlyphCache::outline(const DrawGlyphRun& run, GlyphKey key,
                                                          content::VectorOutline& temporary) {
  if (auto it = outlines_.find(key); it != outlines_.end()) {
    return it->second ? &*it->second : nullptr;
  }
  auto decoded = glyph_outline(run, key.second);
  if (!decoded) {
    const auto code = decoded.error().code;
    if (code != ErrorCode::NotFound && !(run.vector_font && (code == ErrorCode::SyntaxError ||
                                                             code == ErrorCode::UnexpectedEof))) {
      return decoded.error();
    }
    // Remember missing programs, but leave the substitute dependent on the
    // character and advance supplied by each instance.
  } else if (decoded.value().ops.size() >
             std::min(limits_.max_container_elements,
                      limits_.max_decompressed_bytes / sizeof(PathSegment))) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many glyph segments"};
  }
  const auto bytes = sizeof(decltype(outlines_)::value_type) +
                     (decoded ? decoded.value().ops.capacity() * sizeof(content::OutlineOp) : 0);
  if (!entry_limit_ || bytes > byte_limit_) {
    if (!decoded) {
      return nullptr;
    }
    temporary = std::move(decoded).value();
    return &temporary;
  }
  if (outlines_.size() == entry_limit_ || outline_bytes_ + bytes > byte_limit_) {
    outlines_.clear();
    outline_bytes_ = 0;
  }
  outline_bytes_ += bytes;
  auto& entry = outlines_[key];
  return decoded ? &entry.emplace(std::move(decoded).value()) : nullptr;
}

Result<GlyphPaths> GlyphCache::paths(const DrawGlyphRun& run, const PositionedGlyph& glyph) {
  if (!run.truetype && !run.vector_font) {
    return lettering(run, glyph, scale_, limits_);
  }
  content::VectorOutline temporary;
  auto shape = outline(run, {font_id(run), glyph.gid}, temporary);
  if (!shape) {
    return shape.error();
  }
  if (!shape.value()) {
    return lettering(run, glyph, scale_, limits_);
  }
  auto lines = contours(*shape.value(), glyph_transform(run, glyph), scale_, limits_);
  if (!lines) {
    return lines.error();
  }
  return GlyphPaths{std::move(lines).value(), {}};
}

Result<std::optional<GlyphMaskView>> GlyphCache::mask(const DrawGlyphRun& run,
                                                      const PositionedGlyph& glyph) {
  constexpr std::optional<GlyphMaskView> fallback{};
  if (run.render_mode != 0 || (!run.truetype && !run.vector_font) || !entry_limit_) {
    return fallback;
  }
  const auto m = glyph_transform(run, glyph);
  // Quantize before generating the mask as well as before lookup. Otherwise
  // workers that see the same key in a different order would disagree.
  // Break half-step ties towards +infinity, including left of the page,
  // so whole-pixel translations never change the phase.
  const auto x = std::floor(m.e * scale_ * 4 + .5) / 4;
  const auto y = std::floor(m.f * scale_ * 4 + .5) / 4;
  if (!(std::abs(x) <= 0x1p40 && std::abs(y) <= 0x1p40)) {
    return fallback;
  }
  const auto base_x = std::floor(x), base_y = std::floor(y);
  MaskKey key{{font_id(run), glyph.gid},
              {m.a * scale_, m.b * scale_, m.c * scale_, m.d * scale_},
              static_cast<unsigned>((x - base_x) * 4),
              static_cast<unsigned>((y - base_y) * 4)};
  for (auto& coefficient : key.linear) {
    if (!std::isfinite(coefficient)) {
      return fallback;
    }
    // Suppress arithmetic noise below 1e-10 px per font unit. Keep extreme
    // scales intact to avoid collapsing tiny transforms or losing precision.
    if (std::abs(coefficient) >= 1e-5 && std::abs(coefficient) < 1e5) {
      coefficient = std::round(coefficient * 1e10) / 1e10;
    }
  }
  const auto view = [&](const Mask& mask) {
    return std::optional{GlyphMaskView{static_cast<std::int64_t>(base_x) + mask.left,
                                       static_cast<std::int64_t>(base_y) + mask.top, mask.width,
                                       mask.height, mask.pixels}};
  };
  if (auto it = masks_.find(key); it != masks_.end()) {
    return view(it->second);
  }
  content::VectorOutline temporary;
  auto shape = outline(run, key.glyph, temporary);
  if (!shape) {
    return shape.error();
  }
  if (!shape.value()) {
    return fallback;
  }
  const auto [a, b, c, d] = key.linear;
  auto lines = contours(*shape.value(), {a, b, c, d, x - base_x, y - base_y}, 1., limits_);
  if (!lines) {
    return lines.error();
  }
  // Use the actual flattened shape. Font-wide bounds are often much larger
  // and can omit individual overhangs. Keep bearings signed off the canvas.
  double left = 0, top = 0, right = 0, bottom = 0;
  if (!lines.value().empty()) {
    const auto first = lines.value().front().points.front();
    left = right = first.x;
    top = bottom = first.y;
    for (const auto& line : lines.value()) {
      for (const auto p : line.points) {
        left = std::min(left, p.x);
        right = std::max(right, p.x);
        top = std::min(top, p.y);
        bottom = std::max(bottom, p.y);
      }
    }
  }
  left = std::floor(left);
  top = std::floor(top);
  const auto width = std::ceil(right) - left, height = std::ceil(bottom) - top;
  if (!(width <= max_side && height <= max_side && std::abs(left) <= 0x1p40 &&
        std::abs(top) <= 0x1p40)) {
    return fallback;
  }
  const auto count = static_cast<std::size_t>(width * height);
  const auto bytes = sizeof(decltype(masks_)::value_type) + count;
  if (bytes > byte_limit_) {
    return fallback;
  }
  for (auto& line : lines.value()) {
    for (auto& p : line.points) {
      p.x -= left;
      p.y -= top;
    }
  }
  Mask mask{static_cast<std::int64_t>(left), static_cast<std::int64_t>(top),
            static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
            std::vector<std::uint8_t>(count)};
  auto status = scan_.scan(
      lines.value(), FillRule::NonZero, [&](auto row, auto column, std::span<const double> span) {
        if (column < mask.width && row < mask.height) {
          auto i = row * mask.width + column;
          for (double value : span.first(std::min<std::size_t>(span.size(), mask.width - column))) {
            mask.pixels[i++] = static_cast<std::uint8_t>(value * 255 + .5);
          }
        }
      });
  if (!status) {
    return status.error();
  }
  if (masks_.size() == entry_limit_ || mask_bytes_ + bytes > byte_limit_) {
    masks_.clear();
    mask_bytes_ = 0;
  }
  mask_bytes_ += bytes;
  return view(masks_.emplace(key, std::move(mask)).first->second);
}

}  // namespace vellum::render::detail
