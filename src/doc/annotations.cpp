#include "vellum/doc/annotations.hpp"

#include <algorithm>
#include <cmath>
#include <set>
#include <span>
#include <string_view>
#include <utility>

#include "../content/image_import.hpp"
#include "annotations_internal.hpp"
#include "doc_util.hpp"
#include "field_appearance.hpp"
#include "outline.hpp"
#include "page_tree.hpp"
#include "truetype_subset.hpp"
#include "utf8.hpp"
#include "vellum/cos/serializer.hpp"

namespace vellum::doc {
namespace {

using cos::CosArray;
using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using detail::lookup;
using RGB = std::array<double, 3>;

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

struct AnnotationPage {
  std::vector<PageInfo> pages;
  CosRef ref;
  CosDict dict;
  CosArray annotations;

  // Even an indirect /Annots array may be shared. Install a private array
  // without changing the ownership or identity of any surviving entries.
  Result<void> save(Document& doc) {
    if (annotations.elements.empty()) {
      detail::erase(dict, "Annots");
    } else {
      dict.set("Annots", CosObject::make_array(std::move(annotations)));
    }
    return doc.replace_object(ref, CosObject::make_dict(std::move(dict)));
  }
};

Result<AnnotationPage> load_page(const Document& doc, CosRef ref,
                                 std::vector<PageInfo> pages = {}) {
  auto page = doc.dereference(CosObject(ref));
  if (!page) {
    return page.error();
  }
  if (!page.value().is_dict()) {
    return invalid("Expected a page dictionary");
  }
  AnnotationPage result{std::move(pages), ref, *page.value().as_dict(), {}};
  auto annotations = detail::lookup(doc, result.dict, "Annots");
  if (!annotations) {
    return annotations.error();
  }
  if (const auto* array = annotations.value().as_array()) {
    if (array->elements.size() > doc.limits().max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many page annotations"};
    }
    result.annotations = *array;
  } else if (!annotations.value().is_null()) {
    return invalid("Expected /Annots array");
  }
  return result;
}

Result<AnnotationPage> load_page(const Document& doc, std::size_t index) {
  auto pages = list_pages(doc);
  if (!pages) {
    return pages.error();
  }
  if (index >= pages.value().size()) {
    return Error{ErrorCode::NotFound, 0, "Page index out of range"};
  }
  const auto ref = pages.value()[index].ref;
  return load_page(doc, ref, std::move(pages.value()));
}

Result<double> number(const Document& doc, const CosObject& value) {
  auto resolved = doc.dereference(value);
  if (!resolved) {
    return resolved.error();
  }
  auto n = resolved.value().as_number();
  if (!n || !std::isfinite(*n)) {
    return invalid("Invalid annotation coordinate");
  }
  return *n;
}

Result<std::optional<RGB>> read_color(const Document& doc, const CosDict& dict,
                                      std::string_view key) {
  auto color = lookup(doc, dict, key);
  if (!color) {
    return color.error();
  }
  const auto* array = color.value().as_array();
  if (!array || array->elements.size() > 4) {
    return std::optional<RGB>{};
  }
  std::array<double, 4> components{};
  for (std::size_t i = 0; i < array->elements.size(); ++i) {
    auto component = number(doc, array->elements[i]);
    if (!component) {
      return component.error();
    }
    components[i] = std::clamp(component.value(), 0., 1.);
  }
  return detail::appearance_rgb(std::span(components).first(array->elements.size()));
}

Result<double> read_width(const Document& doc, const CosDict& dict, std::string_view type) {
  auto bs = lookup(doc, dict, "BS");
  if (!bs) {
    return bs.error();
  }
  if (const auto* style = bs.value().as_dict()) {
    if (const auto* width = style->get("W")) {
      return number(doc, *width);
    }
  }
  auto border = lookup(doc, dict, "Border");
  if (!border) {
    return border.error();
  }
  if (const auto* array = border.value().as_array(); array && array->elements.size() >= 3) {
    return number(doc, array->elements[2]);
  }
  return (type == "FreeText" && !dict.contains("CL")) || type == "Link" ? 0. : 1.;
}

Result<void> geometry(const Document& doc, const CosDict& dict, AnnotationInfo& info,
                      std::size_t& remaining, std::vector<detail::Quad>* vertices) {
  const auto limit = doc.limits().max_container_elements;
  auto rect = detail::appearance_box(doc, dict, "Rect");
  if (!rect) {
    return rect.error();
  }
  info.rect = rect.value();
  auto points = lookup(doc, dict, "QuadPoints");
  if (!points) {
    return points.error();
  }
  if (!points.value().is_null()) {
    const auto* quads = points.value().as_array();
    if (!quads || quads->elements.size() % 8 != 0) {
      return invalid("Expected groups of eight annotation /QuadPoints coordinates");
    }
    const auto& coords = quads->elements;
    if (coords.size() > limit || coords.size() / 2 > remaining) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many annotation quadrilaterals"};
    }
    remaining -= coords.size() / 2;
    for (std::size_t i = 0; i < coords.size(); i += 8) {
      detail::Quad quad{};
      PageBox box;
      for (std::size_t j = 0; j < 8; ++j) {
        auto coordinate = number(doc, coords[i + j]);
        if (!coordinate) {
          return coordinate.error();
        }
        const double n = coordinate.value();
        quad[j / 2][j % 2] = n;
        double& low = j % 2 == 0 ? box.x0 : box.y0;
        double& high = j % 2 == 0 ? box.x1 : box.y1;
        low = j < 2 ? n : std::min(low, n);
        high = j < 2 ? n : std::max(high, n);
      }
      info.quad_rects.push_back(box);
      if (vertices) {
        vertices->push_back(quad);
      }
    }
  }

  auto ink = lookup(doc, dict, "InkList");
  if (!ink || ink.value().is_null()) {
    return ink ? Result<void>{} : ink.error();
  }
  const auto* strokes = ink.value().as_array();
  if (!strokes) {
    return invalid("Expected /InkList array");
  }
  if (strokes->elements.size() > limit) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many ink strokes"};
  }
  for (const auto& item : strokes->elements) {
    auto path = doc.dereference(item);
    if (!path) {
      return path.error();
    }
    const auto* stroke = path.value().as_array();
    if (!stroke || stroke->elements.empty() || stroke->elements.size() % 2 != 0) {
      return invalid("Expected pairs of ink coordinates");
    }
    const auto& coords = stroke->elements;
    if (coords.size() > limit || coords.size() / 2 > remaining) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many ink points"};
    }
    remaining -= coords.size() / 2;
    auto& out = info.ink_strokes.emplace_back();
    out.reserve(coords.size() / 2);
    for (std::size_t i = 0; i < coords.size(); i += 2) {
      auto x = number(doc, coords[i]);
      auto y = number(doc, coords[i + 1]);
      if (!x || !y) {
        return !x ? x.error() : y.error();
      }
      out.push_back({x.value(), y.value()});
    }
  }
  return {};
}

}  // namespace

// Preserve the original stream reference for recursion detection and caching.
Result<CosObject> detail::normal_appearance(const Document& doc, const CosDict& annotation) {
  auto ap = lookup(doc, annotation, "AP");
  if (!ap) {
    return ap.error();
  }
  const auto* dict = ap.value().as_dict();
  const auto* normal = dict ? dict->get("N") : nullptr;
  if (!normal) {
    return CosObject{};
  }
  auto value = doc.dereference(*normal);
  if (!value) {
    return value.error();
  }
  if (value.value().is_stream()) {
    return *normal;
  }
  if (const auto* states = value.value().as_dict()) {
    auto state = lookup(doc, annotation, "AS");
    if (!state) {
      return state.error();
    }
    if (const auto* name = state.value().as_name()) {
      if (const auto* selected = states->get(name->value)) {
        return *selected;
      }
    }
  }
  return CosObject{};
}

// A broken optional appearance should not blank the whole page. Security
// limits still apply to every attempted appearance, including failed ones.
bool detail::annotation_limit_exceeded(const Error& error) {
  return error.code == ErrorCode::ContainerLimitExceeded ||
         error.code == ErrorCode::DecompressionLimitExceeded ||
         error.code == ErrorCode::StringLimitExceeded ||
         error.code == ErrorCode::NestingDepthExceeded;
}

bool detail::recover_annotation(const Document& doc, const Error& error) {
  if (annotation_limit_exceeded(error)) {
    return false;
  }
  doc.add_diagnostic({error.offset, error.message});
  return true;
}

Result<void> detail::read_visual(const Document& doc, const CosDict& dict, AnnotationInfo& info,
                                 std::size_t& remaining_points, std::vector<Quad>* quads) {
  auto subtype = lookup(doc, dict, "Subtype");
  if (!subtype) {
    return subtype.error();
  }
  if (!subtype.value().is_name()) {
    return invalid("Expected annotation /Subtype name");
  }
  info.subtype = subtype.value().as_name()->value;
  auto flags = lookup(doc, dict, "F");
  auto rotation = lookup(doc, dict, "Rotate");
  auto opacity = lookup(doc, dict, "CA");
  if (!flags || !rotation || !opacity) {
    return !flags ? flags.error() : !rotation ? rotation.error() : opacity.error();
  }
  info.flags = static_cast<std::uint32_t>(flags.value().as_int().value_or(0));
  const auto angle = rotation.value().as_int().value_or(0);
  if (angle % 90 == 0) {
    info.rotation = static_cast<int>((angle % 360 + 360) % 360);
  }
  info.opacity = std::clamp(
      opacity.value().as_number().value_or(info.subtype == "Highlight" ? .35 : 1.), 0., 1.);
  auto width = read_width(doc, dict, info.subtype);
  auto color = read_color(doc, dict, "C");
  auto interior = read_color(doc, dict, "IC");
  if (!width || !color || !interior) {
    return !width ? width.error() : !color ? color.error() : interior.error();
  }
  info.border_width = std::max(width.value(), 0.);
  info.color_rgb = color.value();
  info.interior_color_rgb = interior.value();
  if (info.subtype == "FreeText" || info.subtype == "Redact") {
    auto style = read_appearance_style(doc, {}, dict);
    if (!style) {
      return style.error();
    }
    if (style.value().size > 0) {
      info.font_size = style.value().size;
    }
    if (info.subtype == "FreeText") {
      info.font_name = style.value().font;
      // FreeText uses /C for the background and /DA for the text color.
      if (!info.interior_color_rgb && style.value().rgb) {
        info.interior_color_rgb = color.value();
      }
      if (style.value().rgb) {
        info.color_rgb = style.value().rgb;
      }
    } else if (!info.color_rgb) {
      info.color_rgb = info.interior_color_rgb;
    }
  }
  if (auto status = geometry(doc, dict, info, remaining_points, quads); !status) {
    return status;
  }
  return read_shape(doc, dict, info, remaining_points);
}

detail::Quad detail::markup_quad(PageBox box, int rotation) {
  const auto [l, b, r, t] = box;
  // Adobe-compatible Z order: top left/right followed by bottom left/right.
  switch (rotation) {
    case 90:
      return {{{l, b}, {l, t}, {r, b}, {r, t}}};
    case 180:
      return {{{r, b}, {l, b}, {r, t}, {l, t}}};
    case 270:
      return {{{r, t}, {r, b}, {l, t}, {l, b}}};
    default:
      return {{{l, t}, {r, t}, {l, b}, {r, b}}};
  }
}

std::string detail::rgb_operands(RGB color) {
  return cos::format_pdf_real(color[0]) + " " + cos::format_pdf_real(color[1]) + " " +
         cos::format_pdf_real(color[2]);
}

RGB detail::default_annotation_color(std::string_view subtype) {
  if (subtype == "Highlight") {
    return {1, 1, 0};
  }
  if (subtype == "Text") {
    return {247. / 255, 208. / 255, 70. / 255};
  }
  return {};
}

namespace {

Result<CosDict> normal_bindings(const Document& doc, const CosDict& dict, std::string_view type) {
  auto selected = detail::normal_appearance(doc, dict);
  if (!selected) {
    return selected.error();
  }
  auto normal = doc.dereference(selected.value());
  if (!normal) {
    return normal.error();
  }
  const auto* stream = normal.value().as_stream();
  if (!stream) {
    return CosDict{};
  }
  auto resources = detail::optional_dict(doc, stream->dict, "Resources");
  if (!resources) {
    return resources.error();
  }
  return detail::optional_dict(doc, resources.value(), type);
}

// /DA names a resource, not necessarily the font's PostScript name. Keep
// its indirect reference so style edits do not allocate another subset.
Result<CosObject> normal_resource(const Document& doc, const CosDict& dict, std::string_view type,
                                  std::string_view name) {
  auto bindings = normal_bindings(doc, dict, type);
  if (!bindings) {
    return bindings.error();
  }
  if (const auto* resource = bindings.value().get(name)) {
    return *resource;
  }
  // Some producers use different aliases in the appearance and /DA.
  const auto& entries = bindings.value().entries;
  return type == "Font" && entries.size() == 1 ? entries.front().value : CosObject{};
}

Result<std::vector<AnnotationInfo>> inspect(const Document& doc, const AnnotationPage& page) {
  detail::DestinationCache destinations;
  auto remaining_points = doc.limits().max_container_elements;
  auto remaining_bytes = doc.limits().max_decompressed_bytes;
  std::vector<AnnotationInfo> result;
  for (const auto& item : page.annotations.elements) {
    auto value = doc.dereference(item);
    if (!value) {
      return value.error();
    }
    const auto* dict = value.value().as_dict();
    if (!dict) {
      return invalid("Expected annotation dictionary");
    }
    AnnotationInfo info;
    info.index = result.size();
    info.ref = item.as_ref().value_or(CosRef{});
    if (auto status = detail::read_visual(doc, *dict, info, remaining_points); !status) {
      return status.error();
    }
    if (info.subtype == "FreeText") {
      auto resource = normal_resource(doc, *dict, "Font", info.font_name);
      auto font = resource ? doc.dereference(resource.value()) : std::move(resource);
      // /AP is optional. A broken font reference must not make unrelated
      // annotations disappear from the inspector or prevent a font change.
      if (!font && !detail::recover_annotation(doc, font.error())) {
        return font.error();
      }
      if (const auto* definition = font ? font.value().as_dict() : nullptr) {
        if (auto base = definition->get_name("BaseFont")) {
          info.font_name = *base;
        }
        info.font_is_composite = definition->get_name("Subtype") == "Type0";
      } else if (info.font_name == "Helv") {
        info.font_name = "Helvetica";
      }
    }
    auto contents = detail::text_field(doc, *dict, "Contents");
    auto author = detail::text_field(doc, *dict, "T");
    auto overlay = detail::text_field(doc, *dict, "OverlayText");
    if (!contents || !author || !overlay) {
      return !contents ? contents.error() : !author ? author.error() : overlay.error();
    }
    info.contents = std::move(contents.value());
    info.author = std::move(author.value());
    info.overlay_text = std::move(overlay.value());
    if (dict->contains("A")) {
      auto action = detail::optional_dict(doc, *dict, "A");
      if (!action) {
        return action.error();
      }
      auto type = detail::lookup(doc, action.value(), "S");
      if (!type) {
        return type.error();
      }
      if (type.value().is_name() && type.value().as_name()->value == "URI") {
        auto uri = detail::lookup(doc, action.value(), "URI");
        if (!uri) {
          return uri.error();
        }
        if (uri.value().is_string()) {
          info.uri = uri.value().as_string()->bytes;
        }
      }
    }
    if (!page.pages.empty() && !info.uri && (dict->contains("Dest") || dict->contains("A"))) {
      auto dest = destinations.read(doc, *dict, page.pages);
      if (!dest) {
        return dest.error();
      }
      info.destination = dest.value();
      if (info.destination) {
        info.dest_page = info.destination->page;
      }
    }
    for (const auto* text :
         {&info.subtype, &info.font_name, &info.stamp_name,
          info.contents ? &*info.contents : nullptr, info.author ? &*info.author : nullptr,
          info.uri ? &*info.uri : nullptr, info.overlay_text ? &*info.overlay_text : nullptr}) {
      if (text) {
        if (text->size() > doc.limits().max_string_bytes || text->size() > remaining_bytes) {
          return Error{ErrorCode::StringLimitExceeded, 0, "Annotation text exceeds byte limit"};
        }
        remaining_bytes -= text->size();
      }
    }
    result.push_back(std::move(info));
  }
  return result;
}

bool valid_box(PageBox box) {
  return box.x1 > box.x0 && box.y1 > box.y0 && std::isfinite(box.x1 - box.x0) &&
         std::isfinite(box.y1 - box.y0);
}

Result<void> put_geometry(const Document& doc, CosDict& dict, const NewAnnotation& a,
                          std::span<const detail::Quad> quads, std::size_t limit) {
  auto rect = detail::put_shape(doc, dict, a);
  if (!rect) {
    return rect.error();
  }
  // A horizontal or vertical drag may supply zero height or width. Its
  // ordered path and pen thickness determine the non-empty visual bounds.
  const bool path_box = !a.vertices.empty() && a.rect.x0 <= a.rect.x1 && a.rect.y0 <= a.rect.y1;
  if (!valid_box(rect.value()) || (!path_box && a.rect != PageBox{} && !valid_box(a.rect))) {
    return invalid("Expected a finite annotation rectangle of positive size");
  }
  dict.set("Rect", detail::box_object(rect.value()));
  const bool markup =
      a.subtype == "Highlight" || a.subtype == "Underline" || a.subtype == "StrikeOut";
  if (markup || !a.quad_rects.empty() || !quads.empty()) {
    if (std::max({quads.size(), a.quad_rects.size(), std::size_t{1}}) > limit / 8) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many annotation quadrilaterals"};
    }
    CosArray points;
    const auto append = [&](const detail::Quad& q) {
      for (const auto& p : q) {
        for (const auto coordinate : p) {
          points.elements.push_back(CosObject::make_real(coordinate));
        }
      }
    };
    if (!quads.empty()) {
      for (const auto& quad : quads) {
        for (const auto& [x, y] : quad) {
          if (!std::isfinite(x) || !std::isfinite(y)) {
            return invalid("Invalid annotation coordinate");
          }
        }
        append(quad);
      }
    } else if (a.quad_rects.empty()) {
      append(detail::markup_quad(a.rect, a.rotation));
    } else {
      for (const auto box : a.quad_rects) {
        if (!valid_box(box)) {
          return invalid("Invalid annotation coordinate");
        }
        append(detail::markup_quad(box, a.rotation));
      }
    }
    dict.set("QuadPoints", CosObject::make_array(std::move(points)));
  } else {
    detail::erase(dict, "QuadPoints");
  }
  if (a.subtype == "Ink") {
    if (a.ink_strokes.empty()) {
      return invalid("Ink requires at least one stroke");
    }
    CosArray ink;
    std::size_t remaining = limit;
    for (const auto& stroke : a.ink_strokes) {
      if (stroke.empty()) {
        return invalid("Expected pairs of ink coordinates");
      }
      if (stroke.size() > limit / 2 || stroke.size() > remaining) {
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many ink points"};
      }
      remaining -= stroke.size();
      CosArray points;
      for (const auto& point : stroke) {
        for (const double c : point) {
          if (!std::isfinite(c)) {
            return invalid("Invalid annotation coordinate");
          }
          points.elements.push_back(CosObject::make_real(c));
        }
      }
      ink.elements.push_back(CosObject::make_array(std::move(points)));
    }
    dict.set("InkList", CosObject::make_array(std::move(ink)));
  }
  return {};
}

CosObject rgb_array(RGB color) {
  CosArray values;
  for (const auto c : color) {
    values.elements.push_back(CosObject::make_real(c));
  }
  return CosObject::make_array(std::move(values));
}

Result<EmbeddedFont> annotation_font(Document& doc, const CosDict& dict, const NewAnnotation& a,
                                     std::string_view text) {
  if (a.font) {
    return embed_font_for_text(doc, *a.font, text);
  }
  if (a.subtype == "Stamp") {
    auto resource = normal_resource(doc, dict, "Font", "StampFont");
    if (!resource)
      return resource.error();
    return detail::read_appearance_font(doc, resource.value(), "Helvetica-Bold");
  }
  auto style = detail::read_appearance_style(doc, {}, dict);
  if (!style) {
    return style.error();
  }
  const auto& name = style.value().font;
  auto resource = normal_resource(doc, dict, "Font", name);
  if (!resource) {
    return resource.error();
  }
  return detail::read_appearance_font(doc, resource.value(), name);
}

Result<std::vector<EmbeddedFont>> appearance_fonts(Document& doc, const CosDict& dict,
                                                   const NewAnnotation& a) {
  auto contents = detail::text_field(doc, dict, "Contents");
  if (!contents)
    return contents.error();
  auto text = std::move(contents.value()).value_or("");
  if (a.subtype == "Stamp") {
    if (text.empty())
      text = a.stamp_name;
    std::ranges::replace_if(text, [](char c) { return c == '\r' || c == '\n'; }, ' ');
  } else {
    std::erase_if(text, [](char c) { return c == '\r' || c == '\n'; });
  }
  std::ranges::replace(text, '\t', ' ');
  auto selected = annotation_font(doc, dict, a, text);
  if (!selected)
    return selected.error();
  std::vector<EmbeddedFont> faces;
  faces.emplace_back(std::move(selected.value()));
  if ((a.subtype != "Stamp" && a.callout.empty()) || faces.front().can_encode(text))
    return faces;

  // Keep the selected font's glyphs, including their exact metrics. Additional
  // faces are only responsible for characters absent from that encoding.
  std::set<std::uint32_t> required;
  auto tail = std::string_view(text);
  bool primary_used = false;
  while (!tail.empty()) {
    auto cp = detail::next_scalar(tail);
    if (!cp)
      return cp.error();
    if (faces.front().unicode_to_code.contains(cp.value()))
      primary_used = true;
    else
      required.insert(cp.value());
    if (required.size() >= doc.limits().max_container_elements || required.size() >= 65535)
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many characters in font subset"};
  }
  const auto retain = [&](EmbeddedFont face) {
    const auto before = required.size();
    for (const auto& [cp, code] : face.unicode_to_code) required.erase(cp);
    if (required.size() < before)
      faces.push_back(std::move(face));
  };
  // Reuse earlier supplementary subsets on other computers after a save.
  if (!a.font && dict.contains("AP")) {
    auto fonts = normal_bindings(doc, dict, "Font");
    if (!fonts)
      return fonts.error();
    auto prefix = std::string("StampFont_");
    if (a.subtype != "Stamp") {
      auto style = detail::read_appearance_style(doc, {}, dict);
      if (!style)
        return style.error();
      prefix = style.value().font + "_";
    }
    for (const auto& [name, binding] : fonts.value().entries) {
      if (required.empty())
        break;
      if (!name.starts_with(prefix))
        continue;
      auto face = detail::read_appearance_font(doc, binding, name);
      if (!face)
        return face.error();
      retain(std::move(face.value()));
    }
  }
  if (!required.empty()) {
    auto fonts = detail::embed_system_fonts(doc, faces.front().pdf_base_font, required, true);
    if (!fonts)
      return fonts.error();
    for (auto& face : fonts.value()) retain(std::move(face));
  }
  if (!required.empty())
    return Error{ErrorCode::NotFound, 0, "No installed font can display this text"};
  if (!primary_used)
    faces.erase(faces.begin());
  return faces;
}

Result<void> put_style(const Document& doc, CosDict& dict, const NewAnnotation& a,
                       const EmbeddedFont* font) {
  const auto& type = a.subtype;
  const double width = a.border_width.value_or(
      (type == "FreeText" && a.callout.empty()) || type == "Link" ? 0. : 1.);
  const double opacity = a.opacity.value_or(type == "Highlight" ? .35 : 1.);
  if (!(opacity >= 0 && opacity <= 1 && width >= 0 && std::isfinite(width) && a.font_size > 0 &&
        std::isfinite(a.font_size)) ||
      a.rotation < 0 || a.rotation >= 360 || a.rotation % 90 != 0) {
    return invalid("Invalid annotation appearance settings");
  }
  for (const auto& rgb : {a.color_rgb, a.interior_color_rgb}) {
    if (rgb && !std::ranges::all_of(*rgb, [](double c) { return c >= 0 && c <= 1; })) {
      return invalid("Expected annotation RGB values between 0 and 1");
    }
  }
  if (a.rotation || dict.contains("Rotate")) {
    dict.set("Rotate", CosObject::make_int(a.rotation));
  }
  dict.set("F", CosObject::make_int(a.flags));
  dict.set("CA", CosObject::make_real(opacity));
  if (type == "Link") {
    // /BS takes precedence over /Border. Replace it only when the user sets
    // a width, retaining the original border style on target-only edits.
    if (a.border_width || (!dict.contains("Border") && !dict.contains("BS"))) {
      detail::erase(dict, "BS");
      CosArray border{
          {CosObject::make_int(0), CosObject::make_int(0), CosObject::make_real(width)}};
      dict.set("Border", CosObject::make_array(std::move(border)));
    }
    if (a.color_rgb) {
      dict.set("C", rgb_array(*a.color_rgb));
    }
    if (a.border_width || a.color_rgb) {
      // An old normal appearance would hide the new border in PDF readers.
      detail::erase(dict, "AP");
      detail::erase(dict, "AS");
    }
    return {};
  }
  auto border = detail::optional_dict(doc, dict, "BS");
  if (!border) {
    return border.error();
  }
  border.value().set("W", CosObject::make_real(width));
  dict.set("BS", CosObject::make_dict(std::move(border.value())));
  const RGB color = a.color_rgb.value_or(type == "Stamp" ? detail::stamp_color(a.stamp_name)
                                                         : detail::default_annotation_color(type));
  if (type == "FreeText") {
    // /DA controls the text color, /C is the optional background.
    detail::erase(dict, "C");
    if (a.interior_color_rgb) {
      dict.set("C", rgb_array(*a.interior_color_rgb));
    }
  } else {
    dict.set("C", rgb_array(color));
  }
  if (a.interior_color_rgb || type == "Redact") {
    dict.set("IC", rgb_array(a.interior_color_rgb.value_or(color)));
  } else {
    detail::erase(dict, "IC");
  }
  if (type == "FreeText" || (type == "Redact" && dict.contains("OverlayText"))) {
    const auto key = font && !font->pdf_base_font.empty() && font->pdf_base_font != "Helvetica"
                         ? std::string_view(font->pdf_base_font)
                         : std::string_view("Helv");
    auto da = cos::serialize_name(key) + " " + cos::format_pdf_real(a.font_size) + " Tf " +
              (type == "FreeText" ? detail::rgb_operands(color) + " rg" : "1 g");
    if (da.size() > doc.limits().max_string_bytes) {
      return Error{ErrorCode::StringLimitExceeded, 0, "Annotation text exceeds byte limit"};
    }
    dict.set("DA", CosObject::make_string(std::move(da)));
  }
  return {};
}

// An incremental write retains its original header. Advertise any new PDF
// features in the catalog so both incremental and full writes are conforming.
Result<void> annotation_version(Document& doc, const NewAnnotation& a) {
  int minimum = 4;  // ExtGState alpha.
  if (a.measure)
    minimum = 7;
  else if (!a.callout.empty())
    minimum = 6;
  else if (!a.vertices.empty() || a.cloudy_intensity > 0)
    minimum = 5;
  const auto& header = doc.summary().header;
  if (header.major > 1 || header.minor >= minimum)
    return {};
  auto root = detail::catalog(doc);
  if (!root)
    return root.error();
  auto current = lookup(doc, root.value(), "Version");
  if (!current)
    return current.error();
  auto required = "1." + std::to_string(minimum);
  if (current.value().is_name() && current.value().as_name()->value >= required)
    return {};
  root.value().set("Version", CosObject::make_name(std::move(required)));
  return detail::replace_catalog(doc, std::move(root.value()));
}

Result<CosDict> make_annotation(Document& doc, const AnnotationPage& page, const NewAnnotation& a,
                                CosDict dict = {}, std::span<const detail::Quad> quads = {}) {
  const auto& type = a.subtype;
  if (type != "Link" && type != "Text" && type != "Highlight" && type != "Underline" &&
      type != "StrikeOut" && type != "Ink" && type != "FreeText" && type != "Square" &&
      type != "Circle" && type != "Redact" && type != "Line" && type != "Polygon" &&
      type != "PolyLine" && type != "Stamp") {
    return Error{ErrorCode::NotImplemented, 0, "Unsupported annotation subtype"};
  }
  const bool existing_stamp = type == "Stamp" && dict.contains("AP") &&
                              dict.get_name("Name").value_or("Draft") == a.stamp_name &&
                              a.stamp_image.empty();
  dict.set("Type", CosObject::make_name("Annot"));
  dict.set("Subtype", CosObject::make_name(type));
  dict.set("P", CosObject(page.ref));
  const auto limit = doc.limits().max_string_bytes;
  for (const auto& [key, text] : {std::pair{"Contents", &a.contents}, std::pair{"T", &a.author},
                                  std::pair{"OverlayText", &a.overlay_text}}) {
    if (*text) {
      auto encoded = detail::encode_text(**text, limit);
      if (!encoded) {
        return encoded.error();
      }
      dict.set(key, std::move(encoded.value()));
    }
  }
  if (a.uri || a.dest_page || a.destination) {
    if (type != "Link" || (a.uri && (a.dest_page || a.destination))) {
      return invalid("Expected a Link with a single destination");
    }
    if (a.uri) {
      if (a.uri->size() > limit) {
        return Error{ErrorCode::StringLimitExceeded, 0, "Annotation URI exceeds byte limit"};
      }
      if (a.uri->find_first_not_of(" \t\r\n\f\v") == std::string::npos) {
        return invalid("Link URI must not be empty");
      }
      CosDict action;
      action.set("S", CosObject::make_name("URI"));
      action.set("URI", CosObject::make_string(*a.uri));
      dict.set("A", CosObject::make_dict(std::move(action)));
      detail::erase(dict, "Dest");
    } else {
      const auto target = a.destination ? *a.destination : Destination{.page = *a.dest_page};
      auto dest = detail::destination_array(target, page.pages);
      if (!dest) {
        return dest.error();
      }
      dict.set("Dest", std::move(dest.value()));
      detail::erase(dict, "A");
    }
  }
  if (auto status = put_geometry(doc, dict, a, quads, doc.limits().max_container_elements);
      !status) {
    return status.error();
  }
  if (auto status = annotation_version(doc, a); !status)
    return status.error();
  // An imported stamp may contain arbitrary artwork, a non-trivial /Matrix
  // or a state dictionary. Moving or resizing it only changes the placement
  // rectangle. Rebuild an appearance only for our own label or image binding.
  if (existing_stamp) {
    const bool custom = a.stamp_name == "Custom";
    auto bindings = normal_bindings(doc, dict, custom ? "XObject" : "Font");
    if (!bindings)
      return bindings.error();
    if (!bindings.value().contains(custom ? "StampImage" : "StampFont")) {
      if (auto status = put_style(doc, dict, a, nullptr); !status)
        return status.error();
      return dict;
    }
  }
  CosObject image;
  if (type == "Stamp" && dict.get_name("Name") == "Custom") {
    if (!a.stamp_image.empty()) {
      auto imported = content::detail::import_page_image(doc, a.stamp_image);
      if (!imported)
        return imported.error();
      image = CosObject(imported.value());
    } else {
      auto resource = normal_resource(doc, dict, "XObject", "StampImage");
      if (!resource)
        return resource.error();
      if (resource.value().is_null())
        return invalid("Missing stamp image");
      image = resource.value();
    }
  }
  std::vector<EmbeddedFont> fonts;
  if (type == "FreeText" || (type == "Stamp" && image.is_null())) {
    auto selected = appearance_fonts(doc, dict, a);
    if (!selected) {
      return selected.error();
    }
    fonts = std::move(selected.value());
  }
  if (auto status = put_style(doc, dict, a, fonts.empty() ? nullptr : &fonts.front()); !status) {
    return status.error();
  }
  if (type != "Link") {
    auto stream = detail::annotation_appearance(doc, dict, nullptr, fonts, std::move(image));
    if (!stream) {
      return stream.error();
    }
    auto normal = detail::allocate(doc, std::move(stream.value()));
    if (!normal) {
      return normal.error();
    }
    CosDict ap;
    ap.set("N", CosObject(normal.value()));
    dict.set("AP", CosObject::make_dict(std::move(ap)));
    detail::erase(dict, "AS");
  }
  return dict;
}

}  // namespace

Result<std::vector<AnnotationInfo>> list_annotations(const Document& doc, std::size_t page_index) {
  auto page = load_page(doc, page_index);
  if (!page) {
    return page.error();
  }
  return inspect(doc, page.value());
}

Result<CosRef> add_annotation(Document& doc, std::size_t page_index,
                              const NewAnnotation& annotation) {
  auto page = load_page(doc, page_index);
  if (!page) {
    return page.error();
  }
  auto& entries = page.value().annotations.elements;
  if (entries.size() >= doc.limits().max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many page annotations"};
  }
  auto edited = doc;
  auto dict = make_annotation(edited, page.value(), annotation);
  if (!dict) {
    return dict.error();
  }
  auto ref = detail::allocate(edited, CosObject::make_dict(std::move(dict.value())));
  if (!ref) {
    return ref.error();
  }
  entries.emplace_back(ref.value());
  if (auto status = page.value().save(edited); !status) {
    return status.error();
  }
  doc = std::move(edited);
  return ref;
}

Result<void> update_annotation(Document& doc, std::size_t page_index, std::size_t annot_index,
                               const AnnotationPatch& patch) {
  auto page = load_page(doc, page_index);
  if (!page) {
    return page.error();
  }
  auto& entries = page.value().annotations.elements;
  if (annot_index >= entries.size()) {
    return Error{ErrorCode::NotFound, 0, "Annotation index out of range"};
  }
  auto& entry = entries[annot_index];
  auto original = doc.dereference(entry);
  if (!original) {
    return original.error();
  }
  const auto* dict = original.value().as_dict();
  if (!dict) {
    return invalid("Expected annotation dictionary");
  }
  AnnotationInfo info;
  std::vector<detail::Quad> quads;
  auto remaining = doc.limits().max_container_elements;
  if (auto status = detail::read_visual(doc, *dict, info, remaining, &quads); !status) {
    return status.error();
  }
  // Start with the original dictionary, retaining extension keys, text and link
  // actions verbatim unless explicitly edited.
  NewAnnotation a;
  a.subtype = info.subtype;
  a.rect = patch.rect.value_or(info.rect);
  a.contents = patch.contents;
  a.author = patch.author;
  a.uri = patch.uri;
  a.dest_page = patch.dest_page;
  a.destination = patch.destination;
  a.overlay_text = patch.overlay_text;
  if (a.subtype == "Link") {
    // Omitted values leave the original /BS, /Border, /C and /AP untouched.
    a.color_rgb = patch.color_rgb;
    a.border_width = patch.border_width;
  } else {
    a.color_rgb = patch.color_rgb ? patch.color_rgb : info.color_rgb;
    a.border_width = patch.border_width.value_or(info.border_width);
  }
  a.interior_color_rgb =
      patch.interior_color_rgb ? patch.interior_color_rgb : info.interior_color_rgb;
  if (patch.clear_interior)
    a.interior_color_rgb.reset();
  if (a.subtype == "Redact" && patch.color_rgb && !patch.interior_color_rgb) {
    a.interior_color_rgb = patch.color_rgb;
  }
  a.opacity = patch.opacity.value_or(info.opacity);
  a.font_size = patch.font_size.value_or(info.font_size);
  a.font = patch.font;
  a.flags = patch.flags.value_or(info.flags);
  a.rotation = patch.rotation.value_or(info.rotation);
  if (patch.quad_rects) {
    quads.clear();
    a.quad_rects = *patch.quad_rects;
  } else if (a.rotation != info.rotation) {
    for (std::size_t i = 0; i < quads.size(); ++i) {
      quads[i] = detail::markup_quad(info.quad_rects[i], a.rotation);
    }
  }
  a.ink_strokes = patch.ink_strokes ? *patch.ink_strokes : std::move(info.ink_strokes);
  a.vertices = patch.vertices ? *patch.vertices : std::move(info.vertices);
  a.callout = patch.callout ? *patch.callout : std::move(info.callout);
  a.text_box = patch.text_box ? patch.text_box : info.text_box;
  a.line_endings = patch.line_endings.value_or(info.line_endings);
  a.cloudy_intensity = patch.cloudy_intensity.value_or(info.cloudy_intensity);
  a.stamp_name = patch.stamp_name.value_or(info.stamp_name);
  if (patch.stamp_image)
    a.stamp_image = *patch.stamp_image;
  if (patch.stamp_name && !patch.contents && *patch.stamp_name != info.stamp_name)
    a.contents = a.stamp_name;
  a.measure = patch.measure ? patch.measure : info.measure;
  auto fields = *dict;
  if (a.rect != info.rect && valid_box(info.rect)) {
    const auto point = [&](double& x, double& y) {
      x = std::lerp(a.rect.x0, a.rect.x1, (x - info.rect.x0) / (info.rect.x1 - info.rect.x0));
      y = std::lerp(a.rect.y0, a.rect.y1, (y - info.rect.y0) / (info.rect.y1 - info.rect.y0));
    };
    auto map = [&](auto& paths) {
      for (auto& path : paths) {
        for (auto& [x, y] : path) {
          point(x, y);
        }
      }
    };
    map(quads);
    if (!patch.ink_strokes) {
      map(a.ink_strokes);
    }
    if (!patch.vertices) {
      for (auto& [x, y] : a.vertices) point(x, y);
    }
    if (!patch.callout) {
      for (auto& [x, y] : a.callout) point(x, y);
    }
    if (a.text_box && !patch.text_box) {
      auto& [x0, y0, x1, y1] = *a.text_box;
      point(x0, y0);
      point(x1, y1);
    }
  }

  auto edited = doc;
  auto updated = make_annotation(edited, page.value(), a, std::move(fields), quads);
  if (!updated) {
    return updated.error();
  }
  auto value = CosObject::make_dict(std::move(updated.value()));
  // Preserve object identity for owned annotations. Direct entries and
  // annotations without a matching /P may be shared by another page.
  const auto* owner = dict->get("P");
  if (entry.is_ref() && owner && owner->as_ref() == page.value().ref) {
    if (auto status = edited.replace_object(*entry.as_ref(), std::move(value)); !status) {
      return status.error();
    }
  } else {
    auto copy = detail::allocate(edited, std::move(value));
    if (!copy) {
      return copy.error();
    }
    entry = CosObject(copy.value());
    if (auto status = page.value().save(edited); !status) {
      return status.error();
    }
  }
  doc = std::move(edited);
  return {};
}

namespace {

Result<std::size_t> remove_matching(Document& doc, Result<AnnotationPage> page,
                                    const std::function<bool(const AnnotationInfo&)>& pred) {
  if (!pred) {
    return invalid("Expected annotation predicate");
  }
  if (!page) {
    return page.error();
  }
  auto annotations = inspect(doc, page.value());
  if (!annotations) {
    return annotations.error();
  }
  auto& entries = page.value().annotations.elements;
  std::size_t kept = 0;
  for (const auto& info : annotations.value()) {
    if (!pred(info)) {
      entries[kept++] = entries[info.index];
    }
  }
  const auto removed = entries.size() - kept;
  if (removed) {
    entries.resize(kept);
    if (auto status = page.value().save(doc); !status) {
      return status.error();
    }
  }
  return removed;
}

}  // namespace

Result<std::size_t> remove_annotations(Document& doc, std::size_t page_index,
                                       const std::function<bool(const AnnotationInfo&)>& pred) {
  return remove_matching(doc, load_page(doc, page_index), pred);
}

Result<std::vector<AnnotationInfo>> detail::page_annotations(const Document& doc, CosRef ref) {
  auto page = load_page(doc, ref);
  if (!page) {
    return page.error();
  }
  return inspect(doc, page.value());
}

Result<std::size_t> detail::remove_page_annotations(
    Document& doc, CosRef ref, const std::function<bool(const AnnotationInfo&)>& pred) {
  return remove_matching(doc, load_page(doc, ref), pred);
}

}  // namespace vellum::doc
