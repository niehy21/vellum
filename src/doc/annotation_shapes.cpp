#include <algorithm>
#include <charconv>
#include <cmath>
#include <numeric>
#include <string_view>
#include <utility>

#include "annotations_internal.hpp"
#include "doc_util.hpp"
#include "page_tree.hpp"
#include "vellum/cos/serializer.hpp"

namespace vellum::doc {
namespace {

using cos::CosArray;
using cos::CosDict;
using cos::CosObject;
using detail::lookup;
using Point = AnnotationPoint;
using Path = std::span<const Point>;

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

double units_per_point(std::string_view unit) {
  if (unit == "pt")
    return 1;
  if (unit == "mm")
    return 25.4 / 72.;
  if (unit == "cm")
    return 2.54 / 72.;
  if (unit == "in")
    return 1. / 72.;
  if (unit == "m")
    return .0254 / 72.;
  return 0;
}

std::string decimal(double value) {
  char text[384];
  const bool compact = value >= 1e10 || (value > 0 && value < .01);
  const auto result =
      compact ? std::to_chars(text, text + sizeof(text), value, std::chars_format::general, 4)
              : std::to_chars(text, text + sizeof(text), value, std::chars_format::fixed, 2);
  return {text, result.ptr};
}

double length(Point p, Point q) {
  return std::hypot(q[0] - p[0], q[1] - p[1]);
}

bool finite(Point p) {
  return std::isfinite(p[0]) && std::isfinite(p[1]);
}

bool positive(double value) {
  return value > 0 && std::isfinite(value);
}

PageBox bounds(Path points, double pad) {
  const auto [x, y] = points.front();
  PageBox box{x, y, x, y};
  for (const auto& [px, py] : points) {
    box.x0 = std::min(box.x0, px);
    box.y0 = std::min(box.y0, py);
    box.x1 = std::max(box.x1, px);
    box.y1 = std::max(box.y1, py);
  }
  return {box.x0 - pad, box.y0 - pad, box.x1 + pad, box.y1 + pad};
}

PageBox include(PageBox box, PageBox other) {
  if (box == PageBox{})
    return other;
  return {std::min(box.x0, other.x0), std::min(box.y0, other.y0), std::max(box.x1, other.x1),
          std::max(box.y1, other.y1)};
}

// ISO 32000-1, 12.9. The first X number format converts default user space
// into drawing units. Distance and area start in those units and their square.
Result<CosObject> measurement_dictionary(const Document& doc, const MeasureScale& scale) {
  const auto limit = doc.limits().max_string_bytes;
  const auto ratio =
      "1 " + scale.unit + " = " + cos::format_pdf_real(scale.ratio) + " " + scale.unit;
  auto area = detail::encode_text(scale.unit + "²", limit);
  auto label = detail::encode_text(ratio, limit);
  if (!area || !label)
    return !area ? area.error() : label.error();
  const auto format = [](CosObject unit, double factor) {
    CosDict d;
    d.set("Type", CosObject::make_name("NumberFormat"));
    d.set("U", std::move(unit));
    d.set("C", CosObject::make_real(factor));
    d.set("F", CosObject::make_name("D"));
    d.set("D", CosObject::make_int(100));
    return CosObject::make_array({{CosObject::make_dict(std::move(d))}});
  };
  CosDict measure;
  measure.set("Type", CosObject::make_name("Measure"));
  measure.set("Subtype", CosObject::make_name("RL"));
  measure.set("R", std::move(label.value()));
  measure.set(
      "X", format(CosObject::make_string(scale.unit), units_per_point(scale.unit) * scale.ratio));
  measure.set("D", format(CosObject::make_string(scale.unit), 1));
  measure.set("A", format(std::move(area.value()), 1));
  return CosObject::make_dict(std::move(measure));
}

Result<void> read_measure(const Document& doc, const CosDict& dict, AnnotationInfo& info) {
  auto measure = lookup(doc, dict, "Measure");
  if (!measure)
    return measure.error();
  const auto* data = measure.value().as_dict();
  if (!data || data->get_name("Subtype").value_or("RL") != "RL")
    return {};
  auto formats = lookup(doc, *data, "X");
  if (!formats)
    return formats.error();
  const auto* values = formats.value().as_array();
  if (!values || values->elements.size() != 1 || data->contains("Y"))
    return {};
  auto first = doc.dereference(values->elements.front());
  if (!first)
    return first.error();
  if (const auto* format = first.value().as_dict()) {
    auto unit = detail::text_field(doc, *format, "U");
    auto conversion = lookup(doc, *format, "C");
    if (!unit || !conversion)
      return !unit ? unit.error() : conversion.error();
    const auto u = units_per_point(unit.value().value_or(""));
    // Foreign units and anisotropic measures are left as supplied.
    if (u > 0) {
      const auto ratio = conversion.value().as_number().value_or(0) / u;
      if (positive(ratio))
        info.measure = MeasureScale{*unit.value(), ratio};
    }
  }
  return {};
}

constexpr std::string_view endings[]{"None", "OpenArrow", "ClosedArrow", "Circle", "Diamond"};

LineEnding ending(const CosObject& item) {
  if (const auto* name = item.as_name()) {
    auto found = std::ranges::find(endings, name->value);
    if (found != std::end(endings))
      return static_cast<LineEnding>(found - std::begin(endings));
  }
  return LineEnding::None;
}

Result<void> read_endings(const Document& doc, const CosDict& dict, AnnotationInfo& info) {
  auto le = lookup(doc, dict, "LE");
  if (!le)
    return le.error();
  if (info.subtype == "FreeText") {
    info.line_endings[0] = ending(le.value());
  } else if (const auto* a = le.value().as_array(); a && a->elements.size() == 2) {
    for (std::size_t i = 0; i < 2; ++i) {
      const auto item = doc.dereference(a->elements[i]);
      if (!item)
        return item.error();
      info.line_endings[i] = ending(item.value());
    }
  }
  return {};
}

Result<AnnotationPath> path(const Document& doc, const CosDict& dict, std::string_view key,
                            std::size_t& remaining) {
  auto object = lookup(doc, dict, key);
  if (!object)
    return object.error();
  const auto* array = object.value().as_array();
  if (!array || array->elements.size() % 2 != 0)
    return invalid("Invalid annotation path");
  const auto size = array->elements.size();
  if (size > doc.limits().max_container_elements || size / 2 > remaining) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many annotation vertices"};
  }
  remaining -= size / 2;
  AnnotationPath result(size / 2);
  for (std::size_t i = 0; i < size; ++i) {
    auto coordinate = doc.dereference(array->elements[i]);
    if (!coordinate)
      return coordinate.error();
    const auto n = coordinate.value().as_number();
    if (!n || !std::isfinite(*n))
      return invalid("Invalid annotation coordinate");
    result[i / 2][i % 2] = *n;
  }
  return result;
}

CosObject coordinates(Path points) {
  CosArray array;
  array.elements.reserve(2 * points.size());
  for (const auto& p : points) {
    for (const double n : p) array.elements.push_back(CosObject::make_real(n));
  }
  return CosObject::make_array(std::move(array));
}

bool shape(std::string_view type) {
  return type == "Square" || type == "Circle" || type == "Polygon" || type == "PolyLine";
}

bool valid_count(std::string_view type, std::size_t n) {
  if (type == "Line")
    return n == 2;
  if (type == "FreeText")
    return n == 2 || n == 3;
  if (type == "PolyLine")
    return n >= 2;
  return type == "Polygon" && n >= 3;
}

}  // namespace

Result<Measurement> measure_geometry(Path points, const MeasureScale& scale) {
  const double factor = scale.ratio * units_per_point(scale.unit);
  if (!positive(factor))
    return invalid("Invalid measurement scale");
  if (points.size() < 2 || !std::ranges::all_of(points, finite))
    return invalid("Invalid annotation path");

  // Translate to the first vertex before summing triangle cross products.
  // This preserves precision for small regions far from the page origin.
  const auto [x, y] = points.front();
  double distance = 0, twice_area = 0;
  for (std::size_t i = 1; i < points.size(); ++i) {
    const auto p = points[i - 1], q = points[i];
    distance += length(p, q);
    twice_area += (p[0] - x) * (q[1] - y) - (q[0] - x) * (p[1] - y);
  }
  const double closing = points.size() > 2 ? length(points.back(), points.front()) : 0;
  Measurement result{distance * factor, (distance + closing) * factor,
                     std::abs(twice_area) * .5 * factor * factor};
  if (!std::isfinite(result.perimeter) || !std::isfinite(result.area))
    return invalid("Invalid measurement scale");
  return result;
}

std::string measurement_label(const Measurement& result, const MeasureScale& scale, bool area) {
  if (!area)
    return decimal(result.distance) + " " + scale.unit;
  return decimal(result.area) + " " + scale.unit + "² · " + decimal(result.perimeter) + " " +
         scale.unit;
}

namespace detail {

double cloud_diameter(double intensity) {
  return intensity > 0 ? 5 + intensity * 6 : 0;
}

double ending_size(double width) {
  return std::max(6., width * 4);
}

std::array<double, 3> stamp_color(std::string_view name) {
  if (name == "Approved")
    return {.02, .47, .29};
  if (name == "Confidential")
    return {.78, .1, .16};
  if (name == "Draft")
    return {.75, .33, .02};
  if (name == "Reviewed")
    return {.12, .32, .72};
  return {.39, .19, .63};
}

Result<DimensionCaption> dimension_caption(Path points, const MeasureScale& scale, int rotation) {
  auto result = measure_geometry(points, scale);
  if (!result)
    return result.error();
  auto face = builtin_font("Helvetica-Bold");
  if (!face)
    return face.error();
  auto label = measurement_label(result.value(), scale, points.size() >= 3);
  const auto box = bounds(points, 0);
  double x = std::midpoint(box.x0, box.x1), y = std::midpoint(box.y0, box.y1);
  double dx = .5 * DimensionCaption::size * face.value().width_em(label) + 4, dy = 8;
  if (rotation == 90 || rotation == 270)
    std::swap(dx, dy);
  // Move a short dimension's label above the drawing instead of hiding the
  // whole line. "Above" is relative to the orientation of the page.
  if (box.x1 - box.x0 < 2 * dx + 8 && box.y1 - box.y0 < 2 * dy + 8) {
    if (rotation == 90)
      x = box.x0 - dx - 4;
    else if (rotation == 180)
      y = box.y0 - dy - 4;
    else if (rotation == 270)
      x = box.x1 + dx + 4;
    else
      y = box.y1 + dy + 4;
  }
  return DimensionCaption{
      {x - dx, y - dy, x + dx, y + dy}, std::move(label), std::move(face.value())};
}

Result<void> read_shape(const Document& doc, const CosDict& dict, AnnotationInfo& info,
                        std::size_t& remaining) {
  const auto& type = info.subtype;
  if (type == "Stamp") {
    auto name = lookup(doc, dict, "Name");
    if (!name)
      return name.error();
    info.stamp_name = name.value().is_name() ? name.value().as_name()->value : "Draft";
  }
  if (shape(type) && dict.contains("BE")) {
    auto be = lookup(doc, dict, "BE");
    if (!be)
      return be.error();
    if (const auto* border = be.value().as_dict(); border && border->get_name("S") == "C") {
      auto intensity = lookup(doc, *border, "I");
      if (!intensity)
        return intensity.error();
      info.cloudy_intensity = std::clamp(intensity.value().as_number().value_or(0), 0., 2.);
    }
  }
  const bool callout = type == "FreeText" && dict.contains("CL");
  const bool line = type == "Line";
  if (!line && !callout && type != "Polygon" && type != "PolyLine")
    return {};
  if (line && !dict.contains("L")) {
    info.vertices = {{info.rect.x0, info.rect.y0}, {info.rect.x1, info.rect.y1}};
  } else {
    auto points = path(doc, dict, line ? "L" : callout ? "CL" : "Vertices", remaining);
    if (!points)
      return points.error();
    if (!valid_count(type, points.value().size()))
      return invalid("Invalid annotation path");
    (callout ? info.callout : info.vertices) = std::move(points.value());
  }
  if (callout) {
    auto box = info.rect;
    if (dict.contains("RD")) {
      auto rd = path(doc, dict, "RD", remaining);
      if (!rd)
        return rd.error();
      if (rd.value().size() != 2)
        return invalid("Invalid annotation path");
      box.x0 += rd.value()[0][0];
      box.y0 += rd.value()[0][1];
      box.x1 -= rd.value()[1][0];
      box.y1 -= rd.value()[1][1];
    }
    if (positive(box.x1 - box.x0) && positive(box.y1 - box.y0))
      info.text_box = box;
  }
  if (auto status = read_endings(doc, dict, info); !status)
    return status;
  if ((line || type == "Polygon") && dict.contains("Measure"))
    return read_measure(doc, dict, info);
  return {};
}

Result<PageBox> put_shape(const Document& doc, CosDict& dict, const NewAnnotation& a) {
  auto rect = a.rect;
  const auto& type = a.subtype;
  const auto intensity = a.cloudy_intensity;
  if (!(intensity >= 0 && intensity <= 2) || (intensity > 0 && !shape(type)))
    return invalid("Invalid annotation appearance settings");
  if (intensity > 0) {
    CosDict border;
    border.set("S", CosObject::make_name("C"));
    border.set("I", CosObject::make_real(intensity));
    dict.set("BE", CosObject::make_dict(std::move(border)));
    if (type == "Polygon" && !a.measure)
      dict.set("IT", CosObject::make_name("PolygonCloud"));
  } else if (shape(type)) {
    erase(dict, "BE");
    if (dict.get_name("IT") == "PolygonCloud")
      erase(dict, "IT");
  }
  if (type == "Stamp") {
    const auto name = a.stamp_image.empty() ? a.stamp_name : "Custom";
    if (name.empty() || name.size() > doc.limits().max_string_bytes)
      return invalid("Invalid stamp name");
    dict.set("Name", CosObject::make_name(name));
    if (!dict.contains("Contents") && name != "Custom") {
      dict.set("Contents", CosObject::make_string(name));
    }
  } else if (!a.stamp_image.empty() || !a.stamp_name.empty()) {
    return invalid("Invalid stamp name");
  }
  const bool callout = !a.callout.empty();
  const bool line = type == "Line";
  if ((callout && (type != "FreeText" || !a.vertices.empty())) ||
      (a.measure && !line && type != "Polygon"))
    return invalid("Invalid annotation path");
  if (type == "FreeText" && !callout && dict.contains("CL")) {
    erase(dict, "CL");
    erase(dict, "IT");
    erase(dict, "RD");
    erase(dict, "LE");
  }
  if (!callout && !line && type != "PolyLine" && type != "Polygon") {
    if (!a.vertices.empty())
      return invalid("Invalid annotation path");
    return rect;
  }
  const auto& points = callout ? a.callout : a.vertices;
  if (points.size() > doc.limits().max_container_elements / 2)
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many annotation vertices"};
  if (!valid_count(type, points.size()) || !std::ranges::all_of(points, finite))
    return invalid("Invalid annotation path");
  const double width = a.border_width.value_or(1);
  const auto pad = (width + cloud_diameter(intensity)) * .5;
  auto ends = a.line_endings;
  if (callout && ends[0] == LineEnding::None)
    ends[0] = LineEnding::ClosedArrow;
  if (type == "Polygon")
    ends = {};
  for (const auto e : ends) {
    if (static_cast<std::size_t>(e) >= std::size(endings))
      return invalid("Invalid annotation path");
  }
  rect = include(rect, bounds(points, std::max(pad, .5)));
  const auto marker_pad = ending_size(width) * .55 + .5 * width;
  if (ends[0] != LineEnding::None || (!callout && ends[1] != LineEnding::None))
    rect = include(rect, bounds(points, marker_pad));
  const auto marker = [](LineEnding value) {
    return CosObject::make_name(std::string(endings[static_cast<std::size_t>(value)]));
  };
  dict.set(line ? "L" : callout ? "CL" : "Vertices", coordinates(points));
  if (callout) {
    const auto box = a.text_box.value_or(a.rect);
    if (!positive(box.x1 - box.x0) || !positive(box.y1 - box.y0))
      return invalid("Invalid annotation path");
    rect = include(rect, box);
    dict.set("RD",
             box_object({box.x0 - rect.x0, box.y0 - rect.y0, rect.x1 - box.x1, rect.y1 - box.y1}));
    dict.set("IT", CosObject::make_name("FreeTextCallout"));
    dict.set("LE", marker(ends[0]));
  } else if (type != "Polygon") {
    dict.set("LE", CosObject::make_array({{marker(ends[0]), marker(ends[1])}}));
  }
  if (a.measure) {
    auto caption = dimension_caption(points, *a.measure, a.rotation);
    if (!caption)
      return caption.error();
    auto measure = measurement_dictionary(doc, *a.measure);
    if (!measure)
      return measure.error();
    auto text = encode_text(caption.value().text, doc.limits().max_string_bytes);
    if (!text)
      return text.error();
    dict.set("Measure", std::move(measure.value()));
    dict.set("IT", CosObject::make_name(line ? "LineDimension" : "PolygonDimension"));
    if (line)
      dict.set("Cap", CosObject::make_bool(true));
    dict.set("Contents", std::move(text.value()));
    rect = include(rect, caption.value().box);
    if (line)
      rect = include(rect, bounds(points, 4 + .5 * width));
  }
  return rect;
}

}  // namespace detail
}  // namespace vellum::doc
