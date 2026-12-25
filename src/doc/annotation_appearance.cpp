#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>
#include <utility>

#include "annotations_internal.hpp"
#include "doc_util.hpp"
#include "field_appearance.hpp"
#include "vellum/cos/serializer.hpp"

namespace vellum::doc::detail {
namespace {

using cos::CosDict;
using cos::CosObject;
using cos::format_pdf_real;
using Point = std::array<double, 2>;
using RGB = std::array<double, 3>;

std::string xy(double x, double y) {
  return format_pdf_real(x) + " " + format_pdf_real(y);
}

std::string xy(Point point) {
  return xy(point[0], point[1]);
}

Point offset(Point p, Point v, double scale) {
  return {p[0] + scale * v[0], p[1] + scale * v[1]};
}

Point local(Point p, PageBox box) {
  return {p[0] - box.x0, p[1] - box.y0};
}

constexpr double quarter_circle = .5522847498307936;

void arc(std::string& ops, Point c1, Point c2, Point end) {
  ops += xy(c1) + " " + xy(c2) + " " + xy(end) + " c\n";
}

// Two cubic quarter circles per scallop. The normal is outward for either
// winding direction. Endpoints coincide exactly even at polygon corners.
void scallop(std::string& ops, Point a, Point b, double side) {
  const Point radius{(b[0] - a[0]) / 2, (b[1] - a[1]) / 2};
  const Point normal{side * radius[1], -side * radius[0]};
  const auto top = offset(offset(a, radius, 1), normal, 1);
  arc(ops, offset(a, normal, quarter_circle), offset(top, radius, -quarter_circle), top);
  arc(ops, offset(top, radius, quarter_circle), offset(b, normal, quarter_circle), b);
}

double direction(std::span<const Point> points) {
  const auto origin = points.front();
  double area = 0;
  for (std::size_t i = 1; i < points.size(); ++i) {
    const auto a = offset(points[i - 1], origin, -1);
    const auto b = offset(points[i], origin, -1);
    area += a[0] * b[1] - b[0] * a[1];
  }
  return area < 0 ? -1 : 1;
}

const Error too_many{ErrorCode::ContainerLimitExceeded, 0, "Too many annotation vertices"};
const Error too_long{ErrorCode::DecompressionLimitExceeded, 0, "Appearance exceeds stream limit"};

Result<void> outline(std::string& ops, const SecurityLimits& limits, const AnnotationInfo& info,
                     std::span<const Point> path, bool close) {
  const bool fill = info.interior_color_rgb && info.subtype != "Line" && info.subtype != "FreeText";
  if (info.border_width == 0 && !fill)
    return {};
  if (fill)
    ops += rgb_operands(*info.interior_color_rgb) + " rg\n";
  double diameter = cloud_diameter(info.cloudy_intensity);
  if (info.subtype == "Square") {
    diameter = std::min(
        {diameter, .4 * (info.rect.x1 - info.rect.x0), .4 * (info.rect.y1 - info.rect.y0)});
  }
  const double side = close && diameter > 0 ? direction(path) : 1;
  auto remaining = limits.max_content_ops;
  auto a = local(path.front(), info.rect);
  ops += "1 J 1 j " + xy(a) + " m\n";
  for (std::size_t i = 1; i < path.size() + (close ? 1U : 0U); ++i) {
    const auto b = local(path[i % path.size()], info.rect);
    if (diameter == 0) {
      if (!remaining)
        return too_many;
      --remaining;
      ops += xy(b) + " l\n";
    } else if (a != b) {
      const double length = std::hypot(b[0] - a[0], b[1] - a[1]);
      const double count =
          info.subtype == "Circle" ? 1 : std::max(1., std::ceil(length / diameter));
      if (count > static_cast<double>(remaining / 2))
        return too_many;
      const auto n = static_cast<std::size_t>(count);
      remaining -= 2 * n;
      Point start = a;
      for (std::size_t j = 1; j <= n; ++j) {
        const double t = static_cast<double>(j) / count;
        const Point end{std::lerp(a[0], b[0], t), std::lerp(a[1], b[1], t)};
        scallop(ops, start, end, side);
        if (ops.size() > limits.max_decompressed_bytes)
          return too_long;
        start = end;
      }
    }
    a = b;
    if (ops.size() > limits.max_decompressed_bytes)
      return too_long;
  }
  if (close)
    ops += "h ";
  ops += !fill ? "S\n" : info.border_width == 0 ? "f\n" : "B\n";
  return {};
}

CosDict appearance_resources(const AnnotationInfo& info) {
  CosDict state;
  state.set("Type", CosObject::make_name("ExtGState"));
  state.set("CA", CosObject::make_real(info.opacity));
  state.set("ca", CosObject::make_real(info.opacity));
  if (info.subtype == "Highlight") {
    state.set("BM", CosObject::make_name("Multiply"));
  }
  CosDict gs;
  gs.set("GS", CosObject::make_dict(std::move(state)));
  CosDict resources;
  resources.set("ExtGState", CosObject::make_dict(std::move(gs)));
  return resources;
}

// Markup can follow either ISO counter-clockwise order (first edge is the
// baseline) or Acrobat Z order. Keep both the slope and skew of each quad.
void markup(std::string& ops, Quad q, std::string_view type, double width) {
  const double cross =
      (q[1][0] - q[0][0]) * (q[2][1] - q[0][1]) - (q[1][1] - q[0][1]) * (q[2][0] - q[0][0]);
  if (cross > 0) {
    q = {q[3], q[2], q[0], q[1]};
  }
  const auto point = [](Point p) { return xy(p[0], p[1]); };
  if (type == "Highlight" || type == "Redact") {
    ops += point(q[0]) + " m " + point(q[1]) + " l " + point(q[3]) + " l " + point(q[2]) + " l h\n";
    return;
  }
  const auto edge = [&](Point bottom, Point top) {
    const double height = std::hypot(top[0] - bottom[0], top[1] - bottom[1]);
    const double t = type == "StrikeOut" || height == 0 ? .5 : std::min(.5, .5 * width / height);
    return xy(std::lerp(bottom[0], top[0], t), std::lerp(bottom[1], top[1], t));
  };
  ops += edge(q[2], q[0]) + " m " + edge(q[3], q[1]) + " l\n";
}

std::string ellipse(double w, double h, double inset) {
  // Four Bezier arcs in page units keep the pen circular on non-square ellipses.
  constexpr double k = 0.5522847498307936;
  const double x = w / 2, y = h / 2, dx = k * (x - inset), dy = k * (y - inset);
  const double right = w - inset, top = h - inset;
  return xy(right, y) + " m " + xy(right, y + dy) + " " + xy(x + dx, top) + " " + xy(x, top) +
         " c " + xy(x - dx, top) + " " + xy(inset, y + dy) + " " + xy(inset, y) + " c " +
         xy(inset, y - dy) + " " + xy(x - dx, inset) + " " + xy(x, inset) + " c " +
         xy(x + dx, inset) + " " + xy(right, y - dy) + " " + xy(right, y) + " c h ";
}

// Approximate arc length, then invert the table to distribute equal-sized
// lobes around an ellipse, including the narrow ends of eccentric ellipses.
Result<void> cloud(std::string& ops, const SecurityLimits& limits, const AnnotationInfo& info,
                   double w, double h) {
  const auto& box = info.rect;
  const auto diameter = std::min({cloud_diameter(info.cloudy_intensity), w * .4, h * .4});
  const auto inset = (diameter + std::min({w * .5, h * .5, info.border_width})) * .5;
  if (info.subtype == "Square") {
    const double l = box.x0 + inset, b = box.y0 + inset, r = box.x1 - inset, t = box.y1 - inset;
    const Point corners[]{{l, b}, {r, b}, {r, t}, {l, t}};
    return outline(ops, limits, info, corners, true);
  }
  constexpr std::size_t samples = 256;
  const auto point = [&](double step) -> Point {
    const double angle = (2 * std::numbers::pi / samples) * step;
    return {box.x0 + w / 2 + (w / 2 - inset) * std::cos(angle),
            box.y0 + h / 2 + (h / 2 - inset) * std::sin(angle)};
  };
  std::array<double, samples + 1> lengths{};
  auto a = point(0);
  for (std::size_t i = 1; i <= samples; ++i) {
    const auto b = point(static_cast<double>(i));
    lengths[i] = lengths[i - 1] + std::hypot(b[0] - a[0], b[1] - a[1]);
    a = b;
  }
  const double count = std::max(8., std::ceil(lengths.back() / diameter));
  if (count >
      static_cast<double>(std::min(limits.max_container_elements, limits.max_content_ops / 2)))
    return too_many;
  AnnotationPath path;
  path.reserve(static_cast<std::size_t>(count));
  std::size_t k = 1;
  for (std::size_t i = 0; i < static_cast<std::size_t>(count); ++i) {
    const double target = lengths.back() * (static_cast<double>(i) / count);
    while (k < samples && lengths[k] < target) ++k;
    const double segment = lengths[k] - lengths[k - 1];
    const double t = segment > 0 ? (target - lengths[k - 1]) / segment : 0;
    path.push_back(point(static_cast<double>(k - 1) + t));
  }
  return outline(ops, limits, info, path, true);
}

void marker(std::string& ops, LineEnding end, Point tip, Point toward, double width) {
  if (end == LineEnding::None || width == 0)
    return;
  const double dx = toward[0] - tip[0], dy = toward[1] - tip[1];
  const double length = std::hypot(dx, dy);
  if (!(length > 0))
    return;
  const Point axis{dx / length, dy / length}, normal{axis[1], -axis[0]};
  const double size = ending_size(width);
  const double radius = size * .45;
  if (end == LineEnding::Circle) {
    ops += "q 1 0 0 1 " + xy(tip[0] - radius, tip[1] - radius) + " cm " +
           ellipse(2 * radius, 2 * radius, 0) + "B Q\n";
  } else if (end == LineEnding::Diamond) {
    ops += xy(offset(tip, axis, -radius)) + " m " + xy(offset(tip, normal, radius)) + " l " +
           xy(offset(tip, axis, radius)) + " l " + xy(offset(tip, normal, -radius)) + " l h B\n";
  } else {
    const auto base = offset(tip, axis, std::min(size, length));
    const double half = std::min(size, length) * .42;
    ops += xy(offset(base, normal, half)) + " m " + xy(tip) + " l " +
           xy(offset(base, normal, -half)) + " l ";
    ops += end == LineEnding::OpenArrow ? "S\n" : "h B\n";
  }
}

Result<void> paint_path(std::string& ops, const SecurityLimits& limits,
                        const AnnotationInfo& info) {
  const auto& points = info.callout.empty() ? info.vertices : info.callout;
  if (auto status = outline(ops, limits, info, points, info.subtype == "Polygon"); !status)
    return status;
  if (info.subtype != "Polygon" && info.border_width > 0) {
    if (info.subtype == "Line" && info.interior_color_rgb)
      ops += rgb_operands(*info.interior_color_rgb) + " rg\n";
    const auto first = local(points.front(), info.rect), last = local(points.back(), info.rect);
    std::size_t next = 1, prev = points.size() - 2;
    while (next + 1 < points.size() && points[next] == points.front()) ++next;
    while (prev && points[prev] == points.back()) --prev;
    marker(ops, info.line_endings[0], first, local(points[next], info.rect), info.border_width);
    marker(ops, info.line_endings[1], last, local(points[prev], info.rect), info.border_width);
    if (info.measure && first != last) {
      const double dx = last[0] - first[0], dy = last[1] - first[1];
      const double length = std::hypot(dx, dy);
      const Point tick{dy / length, -dx / length};
      for (auto p : {first, last}) {
        ops += xy(offset(p, tick, -4)) + " m " + xy(offset(p, tick, 4)) + " l S\n";
      }
    }
  }
  return {};
}

void rotate(std::string& ops, int rotation, double& w, double& h);

Result<void> dimension(const Document& doc, std::string& ops, const AnnotationInfo& info,
                       CosDict& resources, RGB color) {
  auto label = dimension_caption(info.vertices, *info.measure, info.rotation);
  if (!label)
    return label.error();
  const auto& [box, text, face] = label.value();
  const double x = box.x0 - info.rect.x0, y = box.y0 - info.rect.y0;
  double width = box.x1 - box.x0, height = box.y1 - box.y0;
  ops += "1 g " + xy(x, y) + " " + xy(width, height) + " re f\n";
  ops += "1 0 0 1 " + xy(x, y) + " cm\n";
  rotate(ops, info.rotation, width, height);
  AppearanceStyle style{.font = "MeasureFont",
                        .size = DimensionCaption::size,
                        .color = rgb_operands(color) + " rg",
                        .alignment = 1,
                        .faces = {&face, 1},
                        .fit_label = true};
  return draw_annotation_text(doc, style, text, width, height, resources, ops);
}

void frame(std::string& ops, const AnnotationInfo& info, double w, double h) {
  const double inset = std::min({info.border_width, w, h}) * .5;
  const bool fill = info.interior_color_rgb.has_value();
  if (!fill && inset == 0) {
    return;
  }
  if (fill) {
    ops += rgb_operands(*info.interior_color_rgb) + " rg\n";
  }
  if (info.subtype == "Circle") {
    ops += ellipse(w, h, inset);
  } else {
    ops += xy(inset, inset) + " " + xy(w - 2 * inset, h - 2 * inset) + " re ";
  }
  ops += !fill ? "S\n" : inset == 0 ? "f\n" : "B\n";
}

void rotate(std::string& ops, int rotation, double& w, double& h) {
  if (rotation == 90) {
    ops += "0 1 -1 0 " + xy(w, 0) + " cm\n";
    std::swap(w, h);
  } else if (rotation == 180) {
    ops += "-1 0 0 -1 " + xy(w, h) + " cm\n";
  } else if (rotation == 270) {
    ops += "0 -1 1 0 " + xy(0, h) + " cm\n";
    std::swap(w, h);
  }
}

// The symbol occupies a unit square. All marks scale with the stamp, and
// the localized label remains PDF text backed by the appearance's own font.
void stamp_symbol(std::string& ops, std::string_view name, double size, double x, double y) {
  const auto scale = format_pdf_real(size);
  ops += "q " + scale + " 0 0 " + scale + " " + xy(x, y) + " cm .115 w 1 J 1 j\n";
  if (name == "Confidential") {
    ops +=
        ".16 .1 .68 .46 re S .3 .56 m .3 .75 l .3 1 .7 1 .7 .75 c .7 .56 l S "
        ".5 .29 m .5 .38 l S\n";
  } else if (name == "Draft") {
    ops +=
        ".09 .08 m .15 .34 l .72 .91 l .92 .71 l .35 .14 l h "
        ".6 .77 m .79 .58 l S\n";
  } else if (name == "Reviewed") {
    ops +=
        ".62 .38 m .91 .09 l S .08 .61 m .08 1.02 .7 1.02 .7 .61 c "
        ".7 .2 .08 .2 .08 .61 c h S\n";
  } else if (name == "Final") {
    ops +=
        ".09 .78 m .92 .78 l .92 .18 l .09 .18 l h S "
        ".3 .49 m .44 .35 l .69 .61 l S\n";
  } else {
    ops += ".15 w .1 .49 m .39 .2 l .92 .81 l S\n";
  }
  ops += "Q\n";
}

Result<void> stamp(const Document& doc, const CosDict& dict, const AnnotationInfo& info,
                   std::string& ops, CosDict& resources, double w, double h,
                   std::span<const EmbeddedFont> faces, CosObject image, RGB color) {
  if (!image.is_null()) {
    CosDict objects;
    objects.set("StampImage", std::move(image));
    resources.set("XObject", CosObject::make_dict(std::move(objects)));
    ops += format_pdf_real(w) + " 0 0 " + format_pdf_real(h) + " 0 0 cm /StampImage Do\n";
    return {};
  }
  if (info.stamp_name == "Custom")
    return Error{ErrorCode::SyntaxError, 0, "Missing stamp image"};
  auto contents = text_field(doc, dict, "Contents");
  if (!contents)
    return contents.error();
  auto label = contents.value().value_or(info.stamp_name);
  if (label.empty())
    label = info.stamp_name;
  std::ranges::replace_if(label, [](char c) { return c == '\r' || c == '\n' || c == '\t'; }, ' ');
  std::optional<EmbeddedFont> builtin;
  if (faces.empty()) {
    auto loaded = builtin_font("Helvetica-Bold");
    if (!loaded)
      return loaded.error();
    builtin.emplace(std::move(loaded.value()));
    faces = {&*builtin, 1};
  }
  const auto side = std::min(w, h);
  const double stroke = std::min(side * .12, side * .055 * info.border_width);
  const double l = stroke / 2, b = l, r = w - l, t = h - l;
  const double radius = side * .14, k = (1 - quarter_circle) * radius;
  if (stroke > 0 || info.interior_color_rgb) {
    ops += "q " + format_pdf_real(stroke) + " w\n";
    if (info.interior_color_rgb)
      ops += rgb_operands(*info.interior_color_rgb) + " rg\n";
    ops += xy(l + radius, b) + " m " + xy(r - radius, b) + " l ";
    arc(ops, {r - k, b}, {r, b + k}, {r, b + radius});
    ops += xy(r, t - radius) + " l ";
    arc(ops, {r, t - k}, {r - k, t}, {r - radius, t});
    ops += xy(l + radius, t) + " l ";
    arc(ops, {l + k, t}, {l, t - k}, {l, t - radius});
    ops += xy(l, b + radius) + " l ";
    arc(ops, {l, b + k}, {l + k, b}, {l + radius, b});
    ops += !info.interior_color_rgb ? "h S Q\n" : stroke > 0 ? "h B Q\n" : "h f Q\n";
  }
  const double pad = .18 * side;
  double start = pad;
  if (w >= 2 * h) {
    stamp_symbol(ops, info.stamp_name, .56 * side, pad, .22 * h);
    start += .7 * side;
  }
  ops += "1 0 0 1 " + xy(start, pad) + " cm\n";
  AppearanceStyle style{.font = "StampFont",
                        .color = rgb_operands(color) + " rg",
                        .alignment = 1,
                        .faces = faces,
                        .fit_label = true};
  return draw_annotation_text(doc, style, label, w - pad - start, h - 2 * pad, resources, ops);
}

void note(std::string& ops, double w, double h) {
  const double side = std::min(w, h);
  ops += format_pdf_real(side) + " 0 0 " + format_pdf_real(side) + " " + xy(0, h - side) +
         " cm\n"
         ".16 .18 .24 RG .05 w 1 J 1 j\n"
         ".15 .06 m .64 .06 l .94 .36 l .94 .85 l .94 .9 .9 .94 .85 .94 c "
         ".15 .94 l .1 .94 .06 .9 .06 .85 c .06 .15 l .06 .1 .1 .06 .15 .06 c h B\n"
         "1 .98 .84 rg .64 .06 m .64 .36 l .94 .36 l h B\n"
         ".25 .69 m .75 .69 l .25 .51 m .6 .51 l S\n";
}

Result<void> paint(const Document& doc, const CosDict& dict, const AnnotationInfo& info,
                   std::vector<Quad>& quads, CosDict& resources, std::string& ops, double w,
                   double h, std::span<const EmbeddedFont> fonts, CosObject stamp_image) {
  const auto& type = info.subtype;
  const double x0 = info.rect.x0, y0 = info.rect.y0;
  const auto position = [&](Point p) { return xy(local(p, info.rect)); };
  const auto budget = doc.limits().max_decompressed_bytes;
  const RGB color = info.color_rgb.value_or(type == "Stamp" ? stamp_color(info.stamp_name)
                                                            : default_annotation_color(type));
  ops += rgb_operands(color) + " RG " + rgb_operands(color) + " rg " +
         format_pdf_real(info.border_width) + " w\n";
  if (type == "Highlight" || type == "Underline" || type == "StrikeOut" || type == "Redact") {
    if (type == "Redact" && info.interior_color_rgb) {
      ops += rgb_operands(*info.interior_color_rgb) + " rg\n";
    }
    if (quads.empty()) {
      quads.push_back(markup_quad(info.rect, info.rotation));
    }
    for (auto& quad : quads) {
      for (auto& p : quad) {
        p[0] -= x0;
        p[1] -= y0;
      }
      markup(ops, quad, type, info.border_width);
      if (ops.size() > budget) {
        return too_long;
      }
    }
    ops += type == "Highlight" || type == "Redact" ? "f\n" : "S\n";
  } else if (type == "Ink") {
    ops += "1 J 1 j\n";
    for (const auto& stroke : info.ink_strokes) {
      ops += position(stroke.front()) + " m ";
      if (stroke.size() == 1) {
        ops += position(stroke.front()) + " l ";
      }
      for (std::size_t i = 1; i < stroke.size(); ++i) {
        ops += position(stroke[i]) + " l ";
        if (ops.size() > budget) {
          return too_long;
        }
      }
      ops += "S\n";
      if (ops.size() > budget) {
        return too_long;
      }
    }
  } else if (type == "Text") {
    rotate(ops, info.rotation, w, h);
    note(ops, w, h);
  } else if (type == "Stamp") {
    rotate(ops, info.rotation, w, h);
    return stamp(doc, dict, info, ops, resources, w, h, fonts, std::move(stamp_image), color);
  } else if (!info.vertices.empty()) {
    if (auto status = paint_path(ops, doc.limits(), info); !status)
      return status;
    if (info.measure)
      return dimension(doc, ops, info, resources, color);
  } else if (info.cloudy_intensity > 0) {
    return cloud(ops, doc.limits(), info, w, h);
  } else {
    if (!info.callout.empty()) {
      if (auto status = paint_path(ops, doc.limits(), info); !status)
        return status;
      const auto box = info.text_box.value_or(info.rect);
      w = box.x1 - box.x0;
      h = box.y1 - box.y0;
      ops += "1 0 0 1 " + xy(box.x0 - x0, box.y0 - y0) + " cm\n";
      ops += "0 0 " + xy(w, h) + " re W n\n";
    }
    frame(ops, info, w, h);
  }

  if (type == "FreeText" || (type == "Redact" && dict.contains("OverlayText"))) {
    auto text = text_field(doc, dict, type == "FreeText" ? "Contents" : "OverlayText");
    if (!text) {
      return text.error();
    }
    rotate(ops, info.rotation, w, h);
    AppearanceStyle style;
    if (!info.font_name.empty()) {
      style.font = info.font_name;
    }
    style.faces = fonts;
    style.text_box = type == "FreeText";
    style.size = info.font_size;
    style.color = type == "Redact" ? "1 g" : rgb_operands(color) + " rg";
    style.alignment = dict.get_int("Q").value_or(0);
    return draw_annotation_text(doc, style, text.value().value_or(""), w, h, resources, ops);
  }
  return {};
}

}  // namespace

Result<CosObject> annotation_appearance(const Document& doc, const CosDict& annotation,
                                        std::size_t* remaining_points,
                                        std::span<const EmbeddedFont> fonts,
                                        CosObject stamp_image) {
  auto subtype = lookup(doc, annotation, "Subtype");
  if (!subtype) {
    return subtype.error();
  }
  if (!subtype.value().is_name()) {
    return CosObject{};
  }
  const auto& type = subtype.value().as_name()->value;
  if (type != "Highlight" && type != "Underline" && type != "StrikeOut" && type != "Ink" &&
      type != "Text" && type != "FreeText" && type != "Square" && type != "Circle" &&
      type != "Line" && type != "Redact" && type != "Link" && type != "Polygon" &&
      type != "PolyLine" && type != "Stamp") {
    return CosObject{};
  }
  auto limit = doc.limits().max_container_elements;
  auto& remaining = remaining_points ? *remaining_points : limit;
  AnnotationInfo info;
  std::vector<Quad> quads;
  if (auto status = read_visual(doc, annotation, info, remaining, &quads); !status) {
    // Fall back to /Rect for malformed markup, but only in the renderer.
    // Keep list/edit strict and never retry on exhausted security budgets.
    if (remaining_points && status.error().code == ErrorCode::SyntaxError &&
        annotation.contains("QuadPoints") &&
        (type == "Highlight" || type == "Underline" || type == "StrikeOut" || type == "Link")) {
      auto fallback = annotation;
      erase(fallback, "QuadPoints");
      return annotation_appearance(doc, fallback, remaining_points);
    }
    return status.error();
  }
  if (type == "Link") {
    // A link only paints its border. In particular, zero is invisible, not a
    // PDF hairline, and an unrelated /IC must never cover the linked content.
    if (info.border_width == 0) {
      return CosObject{};
    }
    info.interior_color_rgb.reset();
  }
  const double w = info.rect.x1 - info.rect.x0;
  const double h = info.rect.y1 - info.rect.y0;
  if (!(w > 0 && h > 0 && std::isfinite(w) && std::isfinite(h))) {
    return CosObject{};
  }
  auto resources = appearance_resources(info);
  std::string ops = "q\n/GS gs\n";
  if (auto status =
          paint(doc, annotation, info, quads, resources, ops, w, h, fonts, std::move(stamp_image));
      !status) {
    return status.error();
  }
  ops += "Q\n";
  return form_stream(doc, w, h, std::move(resources), ops);
}

}  // namespace vellum::doc::detail
