#include "vellum/render/svg_backend.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "glyph_contour.hpp"
#include "raster_glyph.hpp"
#include "vellum/doc/document.hpp"
#include "vellum/render/rasterizer.hpp"

namespace vellum::render {
namespace {

// PDF names are byte strings. Even a valid text mapping can contain a scalar
// that is forbidden in XML 1.0, so check both UTF-8 and the XML Char production.
std::size_t xml_char_length(std::string_view s) {
  if (s.empty()) {
    return 0;
  }
  const auto first = static_cast<unsigned char>(s.front());
  if (first < 128) {
    return first >= 32 || first == 9 || first == 10 || first == 13 ? 1 : 0;
  }
  if (first < 0xc2 || first > 0xf4) {
    return 0;
  }
  const unsigned length = first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
  if (s.size() < length) {
    return 0;
  }
  unsigned cp = first & (0x7fU >> length);
  for (unsigned i = 1; i < length; ++i) {
    const auto byte = static_cast<unsigned char>(s[i]);
    if ((byte & 0xc0U) != 0x80U) {
      return 0;
    }
    cp = (cp << 6) | (byte & 63U);
  }
  if ((length == 3 && cp < 0x800) || (length == 4 && cp < 0x10000) ||
      (cp >= 0xd800 && cp <= 0xdfff) || cp == 0xfffe || cp == 0xffff || cp > 0x10ffff) {
    return 0;
  }
  return length;
}

std::string_view rule_name(FillRule rule) {
  return rule == FillRule::EvenOdd ? "evenodd" : "nonzero";
}

std::string_view blend_name(BlendMode mode) {
  switch (mode) {
    case BlendMode::Multiply:
      return "multiply";
    case BlendMode::Screen:
      return "screen";
    case BlendMode::Overlay:
      return "overlay";
    case BlendMode::Darken:
      return "darken";
    case BlendMode::Lighten:
      return "lighten";
    case BlendMode::ColorDodge:
      return "color-dodge";
    case BlendMode::ColorBurn:
      return "color-burn";
    case BlendMode::HardLight:
      return "hard-light";
    case BlendMode::SoftLight:
      return "soft-light";
    case BlendMode::Difference:
      return "difference";
    case BlendMode::Exclusion:
      return "exclusion";
    case BlendMode::Hue:
      return "hue";
    case BlendMode::Saturation:
      return "saturation";
    case BlendMode::Color:
      return "color";
    case BlendMode::Luminosity:
      return "luminosity";
    default:
      return "normal";
  }
}

class SvgRenderer {
public:
  SvgRenderer(const DisplayList& list, SvgRenderOptions options, SecurityLimits limits)
      : list_(list), options_(options), limits_(limits) {
    options_.precision = std::clamp(options_.precision, 0, 15);
  }

  Result<std::string> render() {
    if (!(list_.width > 0 && list_.height > 0)) {
      return Error{ErrorCode::SyntaxError, 0, "Invalid SVG canvas dimensions"};
    }
    write("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"", list_.width, "\" height=\"",
          list_.height, "\" viewBox=\"0 0 ", list_.width, " ", list_.height, "\">\n<defs>\n");
    definitions();
    write("</defs>\n");
    for (index_ = 0; index_ < list_.commands.size() && ok(); ++index_) {
      const auto& op = list_.commands[index_];
      // A PDF soft mask affects individual paints, independently of clips.
      // Applying a single SVG group mask to all siblings changes overlaps.
      const bool wrap =
          masks_.back() &&
          (std::holds_alternative<FillPath>(op) || std::holds_alternative<StrokePath>(op) ||
           std::holds_alternative<DrawImage>(op) || std::holds_alternative<DrawShading>(op) ||
           std::holds_alternative<DrawGlyphRun>(op));
      if (wrap) {
        write("<g");
        mask_attribute();
        write(">\n");
      }
      std::visit([this](const auto& command) { paint(command); }, op);
      if (wrap) {
        write("</g>\n");
      }
    }
    if (!scopes_.empty() || masks_.back()) {
      fail(ErrorCode::SyntaxError, "Unclosed display list group or clip");
    }
    write("</svg>\n");
    if (!ok()) {
      return error_;
    }
    return std::move(out_);
  }

private:
  enum class Scope { Clip, Group };
  const DisplayList& list_;
  SvgRenderOptions options_;
  SecurityLimits limits_;
  std::vector<Scope> scopes_;
  std::vector<std::optional<std::size_t>> masks_{std::nullopt};
  std::size_t index_ = 0;
  std::string out_;
  Error error_;

  bool ok() const { return error_.code == ErrorCode::None; }

  void fail(ErrorCode code, std::string message) {
    if (ok()) {
      error_ = {code, index_, std::move(message)};
    }
  }

  void append(std::string_view bytes) {
    if (!ok()) {
      return;
    }
    if (bytes.size() > limits_.max_decompressed_bytes - out_.size()) {
      fail(ErrorCode::StringLimitExceeded, "SVG exceeds output byte limit");
    } else {
      out_ += bytes;
    }
  }

  void append(double n) {
    if (!std::isfinite(n)) {
      fail(ErrorCode::SyntaxError, "Non-finite value in SVG");
      return;
    }
    char buffer[340];  // Sign, up to 309 integer digits, decimal point and fraction.
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), n, std::chars_format::fixed,
                                      options_.precision);
    if (result.ec != std::errc{}) {
      fail(ErrorCode::SyntaxError, "Invalid SVG number");
      return;
    }
    std::string_view number(buffer, static_cast<std::size_t>(result.ptr - buffer));
    if (options_.precision > 0) {
      while (number.ends_with('0')) {
        number.remove_suffix(1);
      }
      if (number.ends_with('.')) {
        number.remove_suffix(1);
      }
    }
    append(number == "-0" ? "0" : number);
  }

  template <class... Parts>
  void write(const Parts&... parts) {
    (append(parts), ...);
  }

  void escape(std::string_view text) {
    while (!text.empty() && ok()) {
      const auto length = xml_char_length(text);
      switch (text.front()) {
        case '&':
          append("&amp;");
          break;
        case '<':
          append("&lt;");
          break;
        case '>':
          append("&gt;");
          break;
        case '"':
          append("&quot;");
          break;
        case '\'':
          append("&apos;");
          break;
        default:
          append(length ? text.substr(0, length) : "\xef\xbf\xbd");
          break;
      }
      text.remove_prefix(length ? length : 1);
    }
  }

  void matrix(std::string_view name, const Matrix3x2& m) {
    write(" ", name, "=\"matrix(", m.a, " ", m.b, " ", m.c, " ", m.d, " ", m.e, " ", m.f, ")\"");
  }

  void color(std::string_view name, RgbaColor c) {
    constexpr std::string_view digits = "0123456789abcdef";
    const auto rgb = c.to_u8();
    char hex[7] = {'#'};
    for (unsigned i = 0; i < 3; ++i) {
      hex[2 * i + 1] = digits[rgb[i] >> 4];
      hex[2 * i + 2] = digits[rgb[i] & 15U];
    }
    write(" ", name, name == "stop" ? "-color" : "", "=\"", std::string_view(hex, 7), "\" ", name,
          "-opacity=\"", c.a, "\"");
  }

  void stroke(RgbaColor c, const StrokeStyle& style, bool transformed = false) {
    color("stroke", c);
    const auto cap = style.cap == LineCap::Round    ? "round"
                     : style.cap == LineCap::Square ? "square"
                                                    : "butt";
    const auto join = style.join == LineJoin::Round   ? "round"
                      : style.join == LineJoin::Bevel ? "bevel"
                                                      : "miter";
    // PDF zero-width lines are one device pixel. StrokeStyle is already in
    // page units, even if a text element has an additional transform.
    if (style.line_width == 0 || transformed) {
      write(" vector-effect=\"non-scaling-stroke\"");
    }
    write(" stroke-width=\"", style.line_width == 0 ? 1.0 : style.line_width,
          "\" stroke-linecap=\"", cap, "\" stroke-linejoin=\"", join, "\" stroke-miterlimit=\"",
          style.miter_limit, "\"");
    if (!style.dash_array.empty()) {
      write(" stroke-dasharray=\"");
      for (std::size_t i = 0; i < style.dash_array.size() && ok(); ++i) {
        write(i ? " " : "", style.dash_array[i]);
      }
      write("\" stroke-dashoffset=\"", style.dash_phase, "\"");
    }
  }

  void point(Point p) { write(p.x, " ", p.y); }

  void path(const Path& p, Matrix3x2 inverse = {}) {
    write("<path d=\"");
    for (const auto& segment : p.segments) {
      if (!ok()) {
        return;
      }
      switch (segment.kind) {
        case PathSegment::Kind::MoveTo:
          write("M");
          point(inverse.transform_point(segment.p1));
          break;
        case PathSegment::Kind::LineTo:
          write("L");
          point(inverse.transform_point(segment.p1));
          break;
        case PathSegment::Kind::CubicTo:
          write("C");
          point(inverse.transform_point(segment.p1));
          write(" ");
          point(inverse.transform_point(segment.p2));
          write(" ");
          point(inverse.transform_point(segment.p3));
          break;
        case PathSegment::Kind::Close:
          write("Z");
          break;
      }
    }
    write("\"");
  }

  void paint(const FillPath& fill) {
    path(fill.path);
    write(" fill-rule=\"", rule_name(fill.rule), "\"");
    color("fill", fill.color);
    write("/>\n");
  }

  // Stream a glyph's polygons into one nonzero path. Painting individual
  // polygons would apply a translucent glyph's opacity repeatedly at joins.
  void path(const detail::Polylines& lines, Matrix3x2 inverse = {}) {
    write("<path d=\"");
    for (const auto& line : lines) {
      bool first = true;
      for (const auto& p : line.points) {
        if (!ok()) {
          return;
        }
        write(first ? "M" : "L");
        point(inverse.transform_point(p));
        first = false;
      }
      if (line.closed) {
        write("Z");
      }
    }
    write("\"");
  }

  void stroke_path(const auto& shape, const StrokeStyle& style, RgbaColor ink) {
    const auto& pen = style.pen_transform;
    const auto inverse = pen.invert();
    if (!inverse) {
      fail(ErrorCode::SyntaxError, "Singular stroke transform");
      return;
    }
    path(shape, *inverse);
    if (pen != Matrix3x2{}) {
      matrix("transform", pen);
    }
    write(" fill=\"none\"");
    stroke(ink, style);
    write("/>\n");
  }

  void paint(const StrokePath& line) { stroke_path(line.path, line.style, line.color); }

  void push(Scope scope) {
    if (scopes_.size() >= limits_.max_nesting_depth) {
      fail(ErrorCode::NestingDepthExceeded, "SVG group nesting limit exceeded");
      return;
    }
    scopes_.push_back(scope);
  }

  void pop(Scope scope) {
    if (scopes_.empty() || scopes_.back() != scope) {
      fail(ErrorCode::SyntaxError, "Mismatched display list group or clip");
      return;
    }
    scopes_.pop_back();
    write("</g>\n");
  }

  static bool stroke_mask(const PushClip& clip) {
    return clip.stroke || (clip.glyphs && clip.glyphs->render_mode == 1);
  }

  void paint(const PushClip& clip) {
    push(Scope::Clip);
    write("<g ", stroke_mask(clip) ? "mask" : "clip-path", "=\"url(#clip", std::to_string(index_),
          ")\">\n");
  }

  void paint(const PushGroup& group) {
    push(Scope::Group);
    write("<g");
    mask_attribute();
    masks_.push_back(std::nullopt);
    write(" opacity=\"", group.alpha, "\" style=\"mix-blend-mode:", blend_name(group.blend_mode),
          group.isolated ? ";isolation:isolate" : "", "\">\n");
  }

  void paint(const PopClip&) { pop(Scope::Clip); }
  void paint(const PopGroup&) {
    if (masks_.size() < 2 || masks_.back()) {
      fail(ErrorCode::SyntaxError, "Mismatched SVG group or soft mask");
      return;
    }
    masks_.pop_back();
    pop(Scope::Group);
  }

  void mask_attribute() {
    if (masks_.back()) {
      write(" mask=\"url(#soft", std::to_string(*masks_.back()), ")\"");
    }
  }

  void paint(const PushSoftMask&) {
    if (masks_.back()) {
      fail(ErrorCode::SyntaxError, "Unclosed SVG soft mask");
    }
    masks_.back() = index_;
  }

  void paint(const PopSoftMask&) {
    if (!masks_.back()) {
      fail(ErrorCode::SyntaxError, "Unmatched SVG soft mask");
    }
    masks_.back().reset();
  }

  void stop(double offset, RgbaColor c) {
    write("<stop offset=\"", offset, "\"");
    color("stop", c);
    write("/>\n");
  }

  // SVG pads both ends. A pair of coincident stops makes a hard edge
  // between the painted domain and transparent padding at an unextended end.
  void stops(const std::vector<GradientStop>& values, bool extend0, bool extend1, bool reverse) {
    if (values.empty()) {
      return;
    }
    if (!(reverse ? extend1 : extend0)) {
      auto c = reverse ? values.back().color : values.front().color;
      c.a = 0;
      stop(0, c);
    }
    for (std::size_t i = 0; i < values.size() && ok(); ++i) {
      const auto& value = values[reverse ? values.size() - i - 1 : i];
      stop(reverse ? 1 - value.offset : value.offset, value.color);
    }
    if (!(reverse ? extend0 : extend1)) {
      auto c = reverse ? values.front().color : values.back().color;
      c.a = 0;
      stop(1, c);
    }
  }

  void gradient(const AxialShading& s, const Matrix3x2& transform) {
    write("<linearGradient id=\"gradient", std::to_string(index_),
          "\" gradientUnits=\"userSpaceOnUse\" x1=\"", s.p0.x, "\" y1=\"", s.p0.y, "\" x2=\"",
          s.p1.x, "\" y2=\"", s.p1.y, "\"");
    matrix("gradientTransform", transform);
    write(">\n");
    stops(s.stops, s.extend0, s.extend1, false);
    write("</linearGradient>\n");
  }

  void gradient(const RadialShading& s, const Matrix3x2& transform) {
    // SVG2 requires the focal radius to be smaller than the outer radius.
    const bool reverse = s.r0 > s.r1;
    const auto inner = reverse ? s.c1 : s.c0;
    const auto outer = reverse ? s.c0 : s.c1;
    write("<radialGradient id=\"gradient", std::to_string(index_),
          "\" gradientUnits=\"userSpaceOnUse\" fx=\"", inner.x, "\" fy=\"", inner.y, "\" fr=\"",
          std::min(s.r0, s.r1), "\" cx=\"", outer.x, "\" cy=\"", outer.y, "\" r=\"",
          std::max(s.r0, s.r1), "\"");
    matrix("gradientTransform", transform);
    write(">\n");
    stops(s.stops, s.extend0, s.extend1, reverse);
    write("</radialGradient>\n");
  }

  void raster_layer(DisplayList layer) {
    RasterOptions opts;
    opts.background = {0, 0, 0, 0};
    auto image = rasterize(layer, opts, limits_);
    if (!image) {
      error_ = image.error();
      return;
    }
    const auto transform = Matrix3x2::scale(image.value().width, image.value().height);
    paint(DrawImage{std::move(image).value(), transform});
  }

  void paint(const DrawShading& cmd) {
    if (std::holds_alternative<MeshShading>(cmd.shading) ||
        std::holds_alternative<FunctionShading>(cmd.shading)) {
      raster_layer({list_.width, list_.height, {cmd}});
      return;
    }
    write("<rect width=\"", list_.width, "\" height=\"", list_.height, "\" fill=\"url(#gradient",
          std::to_string(index_), ")\"/>\n");
  }

  // Encode directly in the SVG buffer to avoid a second full image-sized string.
  void base64(std::span<const std::byte> data) {
    constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const auto groups = data.size() / 3 + (data.size() % 3 == 0 ? 0U : 1U);
    if (groups > (limits_.max_decompressed_bytes - out_.size()) / 4) {
      fail(ErrorCode::StringLimitExceeded, "Embedded PNG exceeds SVG byte limit");
      return;
    }
    auto pos = out_.size();
    out_.resize(pos + groups * 4, '=');
    for (std::size_t i = 0; i < data.size(); i += 3) {
      const auto remaining = data.size() - i;
      const auto a = std::to_integer<unsigned>(data[i]);
      const auto b = remaining > 1 ? std::to_integer<unsigned>(data[i + 1]) : 0U;
      const auto c = remaining > 2 ? std::to_integer<unsigned>(data[i + 2]) : 0U;
      out_[pos++] = alphabet[a >> 2];
      out_[pos++] = alphabet[((a & 3U) << 4) | (b >> 4)];
      if (remaining > 1) {
        out_[pos++] = alphabet[((b & 15U) << 2) | (c >> 6)];
      }
      if (remaining > 2) {
        out_[pos++] = alphabet[c & 63U];
      }
    }
  }

  void paint(const DrawImage& cmd) {
    auto png = encode_png(cmd.image);
    if (!png) {
      error_ = png.error();
      return;
    }
    write("<image href=\"data:image/png;base64,");
    base64(png.value());
    write("\" width=\"1\" height=\"1\" preserveAspectRatio=\"none\" opacity=\"", cmd.alpha, "\"");
    if (!cmd.interpolate) {
      write(" image-rendering=\"pixelated\"");
    }
    matrix("transform", cmd.transform);
    write("/>\n");
  }

  void text_style(const DrawGlyphRun& run, bool transformed) {
    const auto mode = run.render_mode & 3;
    if (mode == 0 || mode == 2) {
      color("fill", run.fill);
    } else {
      write(" fill=\"none\"");
    }
    if (mode == 1 || mode == 2) {
      stroke(run.stroke, run.stroke_style, transformed);
    }
  }

  void font_family(std::string_view family) {
    if (family.size() > 7 && family[6] == '+' &&
        family.substr(0, 6).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == family.npos) {
      family.remove_prefix(7);
    }
    escape(family);
    if (family.starts_with("Helvetica")) {
      write(",Arial,sans-serif");
    } else if (family.starts_with("Times")) {
      write(",Times New Roman,serif");
    } else if (family.starts_with("Courier")) {
      write(",Courier New,monospace");
    }
  }

  // SVG text uses a Y-down local frame. Keep each PDF origin (including TJ
  // adjustments) in the attribute lists rather than relying on browser advances.
  void text(const DrawGlyphRun& run, std::span<const PositionedGlyph> glyphs, bool clip) {
    if (glyphs.empty() || !ok()) {
      return;
    }
    const auto& m = run.text_matrix;
    const double sign = std::copysign(1.0, run.font_size);
    const Matrix3x2 local{sign * m.a, sign * m.b, -sign * m.c, -sign * m.d, 0, 0};
    const auto inverse = local.invert();
    if (!inverse) {
      return;
    }
    write("<text xml:space=\"preserve\" font-size=\"", std::abs(run.font_size), "\"");
    if (!run.font_family.empty()) {
      write(" font-family=\"");
      font_family(run.font_family);
      write("\"");
    }
    if (run.is_bold) {
      write(" font-weight=\"bold\"");
    }
    if (run.is_italic) {
      write(" font-style=\"italic\"");
    }
    if (local != Matrix3x2{}) {
      matrix("transform", local);
    }
    if (!clip) {
      text_style(run, local != Matrix3x2{});
    }
    for (auto axis : {"x", "y"}) {
      write(" ", axis, "=\"");
      for (std::size_t j = 0; j < glyphs.size() && ok(); ++j) {
        const auto p = inverse->transform_point(glyphs[j].origin);
        write(j ? " " : "", axis[0] == 'x' ? p.x : p.y);
      }
      write("\"");
    }
    write(">");
    for (const auto& glyph : glyphs) {
      escape(glyph.utf8);
    }
    write("</text>\n");
  }

  void outlines(const DrawGlyphRun& run, const PositionedGlyph& glyph,
                const content::VectorOutline& outline, bool clip) {
    auto transform = detail::glyph_transform(run, glyph);
    const auto& pen = run.stroke_style.pen_transform;
    const auto mode = run.render_mode & 3;
    const bool use_pen = !clip && (mode == 1 || mode == 2) && pen != Matrix3x2{};
    if (use_pen) {
      const auto inverse = pen.invert();
      if (!inverse) {
        fail(ErrorCode::SyntaxError, "Singular glyph stroke transform");
        return;
      }
      transform = Matrix3x2::multiply(transform, *inverse);
    }
    write("<path d=\"");
    using Op = content::OutlineOp::Kind;
    for (const auto& op : outline.ops) {
      switch (op.kind) {
        case Op::MoveTo:
          write("M");
          break;
        case Op::LineTo:
          write("L");
          break;
        case Op::QuadTo:
        case Op::CubicTo:
          write(op.kind == Op::QuadTo ? "Q" : "C");
          point(transform.transform_point(op.c1));
          write(" ");
          if (op.kind == Op::CubicTo) {
            point(transform.transform_point(op.c2));
            write(" ");
          }
          break;
        case Op::Close:
          write("Z");
          continue;
      }
      point(transform.transform_point(op.p));
    }
    write("\"");
    if (use_pen) {
      matrix("transform", pen);
    }
    if (!clip) {
      text_style(run, false);
    }
    write("/>\n");
  }

  bool use_lettering(const DrawGlyphRun& run) const {
    return options_.embed_truetype_paths && (run.substituted || index_ >= list_.first_annotation) &&
           !run.truetype && !run.vector_font;
  }

  void letters(const DrawGlyphRun& run, bool clip) {
    const auto mode = run.render_mode & 3;
    for (const auto& glyph : run.glyphs) {
      if (!ok()) {
        return;
      }
      // Use the same 72 dpi reference scale as the default page raster.
      auto shape = detail::lettering(run, glyph, 1., limits_);
      if (!shape) {
        error_ = shape.error();
        return;
      }
      const auto& [contours, centerlines] = shape.value();
      if ((clip || mode == 0 || mode == 2) && !contours.empty()) {
        path(contours);
        if (!clip) {
          color("fill", run.fill);
        }
        write("/>\n");
      }
      if (!clip && !centerlines.empty()) {
        stroke_path(centerlines, run.stroke_style, run.stroke);
      }
    }
  }

  void glyphs(const DrawGlyphRun& run, bool clip) {
    if (use_lettering(run)) {
      letters(run, clip);
      return;
    }
    const std::span glyphs(run.glyphs);
    std::size_t first = 0;
    for (std::size_t j = 0; j < glyphs.size() && ok(); ++j) {
      const auto& glyph = glyphs[j];
      if (options_.embed_truetype_paths && (run.truetype || run.vector_font)) {
        const auto outline = detail::glyph_outline(run, glyph.gid);
        if (!outline && (outline.error().code == ErrorCode::ContainerLimitExceeded ||
                         outline.error().code == ErrorCode::NestingDepthExceeded ||
                         outline.error().code == ErrorCode::CycleDetected)) {
          error_ = outline.error();
          return;
        }
        // A space in a substitute font has an advance but no ink. Its
        // Unicode text is already retained in the enclosing accessible label.
        if (outline && (run.substituted || !outline.value().ops.empty())) {
          text(run, glyphs.subspan(first, j - first), clip);
          if (!outline.value().ops.empty()) {
            outlines(run, glyph, outline.value(), clip);
          }
          first = j + 1;
          continue;
        }
      }
      // A multi-scalar mapping (e.g. a ligature) consumes just one origin.
      if (glyph.utf8.empty() || xml_char_length(glyph.utf8) != glyph.utf8.size()) {
        text(run, glyphs.subspan(first, j - first), clip);
        if (!glyph.utf8.empty()) {
          text(run, glyphs.subspan(j, 1), clip);
        }
        first = j + 1;
      }
    }
    text(run, glyphs.subspan(first), clip);
  }

  void paint(const DrawGlyphRun& run) {
    if ((run.render_mode & 3) == 3) {
      return;
    }
    if (options_.embed_truetype_paths && (run.substituted || index_ >= list_.first_annotation)) {
      write("<g role=\"img\" aria-label=\"");
      for (const auto& glyph : run.glyphs) {
        escape(glyph.utf8);
      }
      write("\">\n");
      glyphs(run, false);
      write("</g>\n");
      return;
    }
    glyphs(run, false);
  }

  // A definition and its reference share the command index. The two passes
  // stream into one buffer and never need to patch earlier XML.
  void definitions() {
    std::vector<const DrawGlyphRun*> text_clip;
    for (index_ = 0; index_ < list_.commands.size() && ok(); ++index_) {
      const auto& command = list_.commands[index_];
      if (const auto* draw = std::get_if<DrawShading>(&command)) {
        if (const auto* axis = std::get_if<AxialShading>(&draw->shading)) {
          gradient(*axis, draw->transform);
        } else if (const auto* radial = std::get_if<RadialShading>(&draw->shading)) {
          gradient(*radial, draw->transform);
        }
      } else if (const auto* mask = std::get_if<PushSoftMask>(&command)) {
        // Rasterize only the mask, including /BC and /TR. The artwork
        // remains editable SVG. White over transparent works for both
        // luminance and alpha mask implementations.
        using Kind = PathSegment::Kind;
        const auto w = std::ceil(list_.width), h = std::ceil(list_.height);
        Path path_box{{{Kind::MoveTo, {0, 0}},
                       {Kind::LineTo, {w, 0}},
                       {Kind::LineTo, {w, h}},
                       {Kind::LineTo, {0, h}},
                       {Kind::Close}}};
        write("<mask id=\"soft", std::to_string(index_),
              "\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"", list_.width,
              "\" height=\"", list_.height, "\">\n");
        raster_layer(
            {list_.width,
             list_.height,
             {*mask, FillPath{std::move(path_box), FillRule::NonZero, {1, 1, 1}}, PopSoftMask{}}});
        write("</mask>\n");
      } else if (const auto* run = std::get_if<DrawGlyphRun>(&command)) {
        if (run->render_mode >= 4) {
          text_clip.push_back(run);
        }
      } else if (const auto* clip = std::get_if<PushClip>(&command)) {
        // SVG clipPath only uses interiors. A white luminance mask preserves
        // the pen, dashes and joins of path or glyph strokes at any scale.
        if (stroke_mask(*clip)) {
          write("<mask id=\"clip", std::to_string(index_),
                "\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"", list_.width,
                "\" height=\"", list_.height, "\">\n");
          if (clip->glyphs) {
            auto mask_run = *clip->glyphs;
            mask_run.stroke = {1, 1, 1};
            glyphs(mask_run, false);
          } else {
            stroke_path(clip->path, *clip->stroke, {1, 1, 1});
          }
          write("</mask>\n");
          continue;
        }
        write("<clipPath id=\"clip", std::to_string(index_),
              "\" clipPathUnits=\"userSpaceOnUse\">\n");
        if (clip->glyphs) {
          glyphs(*clip->glyphs, true);
        } else if (clip->use_text) {
          for (const auto* part : text_clip) {
            glyphs(*part, true);
          }
          text_clip.clear();
        } else {
          path(clip->path);
          write(" clip-rule=\"", rule_name(clip->rule), "\"/>\n");
        }
        write("</clipPath>\n");
      }
    }
  }
};

}  // namespace

Result<std::string> render_svg(const DisplayList& list, const SvgRenderOptions& opts) {
  return SvgRenderer(list, opts, {}).render();
}

Result<std::string> render_page_svg(const doc::Document& doc, std::size_t page_index,
                                    const SvgRenderOptions& opts, ResourceCache* cache) {
  auto list = build_display_list(doc, page_index, {}, cache);
  if (!list) {
    return list.error();
  }
  return SvgRenderer(list.value(), opts, doc.limits()).render();
}

}  // namespace vellum::render
