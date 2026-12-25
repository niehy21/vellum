#include "editor.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <future>
#include <utility>

#include "../../../src/common/files.hpp"
#include "../../../src/content/image_import.hpp"
#include "../../../src/doc/annotations_internal.hpp"
#include "../../../src/doc/utf8.hpp"

namespace vellum::studio {
namespace {
using content::Rect;

std::array<float, 3> color(const std::array<double, 3>& rgb) {
  return {static_cast<float>(rgb[0]), static_cast<float>(rgb[1]), static_cast<float>(rgb[2])};
}

bool contains(const doc::PageBox& b, content::Point p) {
  return Rect{b.x0, b.y0, b.x1, b.y1}.contains(p);
}

// A line's axis-aligned /Rect can cover most of a page. Test the actual
// strokes, fill and labels so a drawing does not hide unrelated objects.
bool annotation_hit(const doc::AnnotationInfo& a, content::Point p, double slop) {
  const auto& box = a.rect;
  if (!contains(box, p)) {
    if (a.vertices.empty() && a.callout.empty())
      return false;
    if (!contains({box.x0 - slop, box.y0 - slop, box.x1 + slop, box.y1 + slop}, p))
      return false;
  }
  const double radius =
      slop + a.border_width * .5 + doc::detail::cloud_diameter(a.cloudy_intensity) * .5;
  const bool fill = a.interior_color_rgb.has_value();
  if (a.subtype == "Square") {
    return fill || std::min({p.x - box.x0, p.y - box.y0, box.x1 - p.x, box.y1 - p.y}) <= 2 * radius;
  }
  if (a.subtype == "Circle") {
    const double w = (box.x1 - box.x0) * .5, h = (box.y1 - box.y0) * .5;
    const double dx = p.x - box.x0 - w, dy = p.y - box.y0 - h;
    return w > 0 && h > 0 && std::hypot(dx / (w + slop), dy / (h + slop)) <= 1 &&
           (fill || w <= 2 * radius || h <= 2 * radius ||
            std::hypot(dx / (w - 2 * radius), dy / (h - 2 * radius)) >= 1);
  }
  const auto& points = a.callout.empty() ? a.vertices : a.callout;
  if (points.size() < 2 || (a.text_box && contains(*a.text_box, p)))
    return true;
  const auto marker = [&](const doc::AnnotationPoint& v, doc::LineEnding e) {
    return e != doc::LineEnding::None &&
           std::hypot(p.x - v[0], p.y - v[1]) <= slop + doc::detail::ending_size(a.border_width);
  };
  if (marker(points.front(), a.line_endings[0]) || marker(points.back(), a.line_endings[1]))
    return true;
  const bool closed = a.subtype == "Polygon";
  int winding = 0;
  for (std::size_t i = closed ? 0 : 1; i < points.size(); ++i) {
    const auto [x, y] = points[i ? i - 1 : points.size() - 1];
    const auto [u, v] = points[i];
    const double dx = u - x, dy = v - y, n = dx * dx + dy * dy;
    const double t = n > 0 ? std::clamp(((p.x - x) * dx + (p.y - y) * dy) / n, 0., 1.) : 0;
    if (std::hypot(p.x - x - t * dx, p.y - y - t * dy) <= radius)
      return true;
    if (closed && fill && (y > p.y) != (v > p.y) && p.x < x + dx * (p.y - y) / dy)
      winding += v > y ? 1 : -1;
  }
  if (winding)
    return true;
  if (a.measure) {
    // The caption routine offsets short dimensions up in PDF space.
    auto mirrored = points;
    for (auto& v : mirrored) v[1] = -v[1];
    const auto label = doc::detail::dimension_caption(mirrored, *a.measure, 0);
    return label && contains(label.value().box, {p.x, -p.y});
  }
  return false;
}

bool subset_name(std::string_view name) {
  return name.size() > 7 && name[6] == '+' &&
         std::ranges::all_of(name.substr(0, 6), [](char c) { return c >= 'A' && c <= 'Z'; });
}
}  // namespace

bool HoverMenu::update(content::Point mouse, Rect button, Rect menu, bool hovered, bool close) {
  const Rect bridge{button.x0, button.y1, button.x1, menu.y0};
  if (close)
    dismiss();
  else if (state_ == State::Closed && hovered)
    state_ = State::Open;
  if (!button.contains(mouse) && (!open() || (!bridge.contains(mouse) && !menu.contains(mouse))))
    state_ = State::Closed;
  return open();
}

const std::vector<doc::SystemFontInfo>* system_fonts() {
  static const auto scan = std::async(std::launch::async, doc::discover_system_fonts).share();
  return scan.wait_for(std::chrono::seconds(0)) == std::future_status::ready ? &scan.get()
                                                                             : nullptr;
}

bool font_matches(std::string_view name, std::string_view filter) {
  // ASCII case folding leaves multibyte UTF-8 search terms intact.
  const auto fold = [](char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
  return filter.empty() || !std::ranges::search(name, filter, {}, fold, fold).empty();
}

bool font_matches(const doc::SystemFontInfo& face, std::string_view filter) {
  return font_matches(face.display_name, filter) || font_matches(face.family, filter) ||
         font_matches(face.postscript_name, filter) ||
         std::ranges::any_of(face.localized_names,
                             [&](const auto& name) { return font_matches(name, filter); });
}

std::string link_page_label(std::size_t page, const UiText& ui) {
  return ui.tr_fmt("editor.page_number", {std::to_string(page + 1)});
}

bool link_matches(const doc::AnnotationInfo& link, std::string_view filter, const UiText& ui) {
  if (link.subtype != "Link")
    return false;
  if (link.dest_page)
    return link_page_label(*link.dest_page, ui).find(filter) != std::string::npos;
  return link.uri && link.uri->find(filter) != std::string::npos;
}

bool supported_url(std::string_view uri) {
  // PDF URI actions are byte strings. The displayed, copied and launched URL
  // must agree, even when the source contains NUL or invalid UTF-8.
  const auto colon = uri.find(':');
  if (colon == uri.npos || colon > 6)
    return false;
  std::string scheme(uri.substr(0, colon));
  for (char& c : scheme)
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c + ('a' - 'A'));
  uri.remove_prefix(colon + 1);
  if (scheme == "http" || scheme == "https") {
    if (!uri.starts_with("//"))
      return false;
    uri.remove_prefix(2);
    if (uri.find_first_of("/?#") == 0)
      return false;
  } else if (scheme != "mailto") {
    return false;
  }
  if (uri.empty())
    return false;
  while (!uri.empty()) {
    auto scalar = doc::detail::next_scalar(uri);
    if (!scalar)
      return false;
    const auto c = scalar.value();
    if (c <= 0x20 || (c >= 0x7f && c <= 0x9f) || c == '\\' || c == '"' ||
        (c >= 0x2028 && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069))
      return false;
  }
  return true;
}

Editor::Editor() {
  for (std::size_t i = 0; i < stamps_.size(); ++i)
    stamps_[i].color = color(doc::detail::stamp_color(stamp_names[i]));
}

EditorStyle& Editor::style() {
  if (measure_tool(tool))
    return measurement_;
  if (shape_tool(tool))
    return tool == Tool::Callout ? callout_ : shape_;
  if (tool == Tool::Stamp)
    return stamps_[static_cast<std::size_t>(stamp)];
  switch (tool) {
    case Tool::Comment:
      return note_;
    case Tool::Ink:
      return pen_;
    case Tool::TextBox:
      return text_;
    case Tool::Link:
      return link_;
    default:
      return marker_;
  }
}

const char* Editor::markup_type() const {
  if (markup == Markup::Underline)
    return "Underline";
  if (markup == Markup::StrikeOut)
    return "StrikeOut";
  return "Highlight";
}

void Editor::activate(Tool next) {
  placement_ = {};
  review = {};
  if (shape_tool(next)) {
    shape = next;
    if (next == Tool::Line || next == Tool::Arrow || next == Tool::PolyLine ||
        next == Tool::Callout) {
      shapes.endings = {};
      if (next == Tool::Arrow)
        shapes.endings[1] = doc::LineEnding::ClosedArrow;
      if (next == Tool::Callout)
        shapes.endings[0] = doc::LineEnding::ClosedArrow;
    }
  }
  if (measure_tool(next))
    measure = next;
  if (next == Tool::Select || next == Tool::EditObject || next == Tool::Paragraph)
    select_mode = next == Tool::Select      ? SelectMode::Text
                  : next == Tool::Paragraph ? SelectMode::Paragraph
                                            : SelectMode::Object;
  if ((next == Tool::Select && (tool == Tool::EditObject || tool == Tool::Paragraph)) ||
      (next == Tool::EditObject && tool == Tool::Paragraph))
    deselect();
  tool = next;
  show_panel = next != Tool::Select && next != Tool::Pan && next != Tool::Redact && !placing();
  if (next != Tool::Select && next != Tool::EditObject)
    deselect();
}

void Editor::synchronize(const StudioController& model) {
  if (page_ != model.current_page() || revision_ != model.revision()) {
    if (revision_ != model.revision()) {
      pick_.reset();
      navigation.reset();
      external_url.reset();
    }
    page_ = model.current_page();
    revision_ = model.revision();
    // Keep the chosen file while navigating. A crop rectangle, however,
    // only describes one particular page at one particular revision.
    review = {};
    placement_.anchor.reset();
    placement_.rect = tool == Tool::Crop ? model.page_bounds(page_) : Rect{};
    deselect();
    annotations_.reset();
    objects_.reset();
    paragraphs_.reset();
    reveal.reset();
  }
}

std::span<const doc::AnnotationInfo> Editor::read_annotations(StudioController& model) {
  synchronize(model);
  if (!annotations_)
    annotations_ = model.annotations(page_);
  if (!*annotations_)
    return {};
  return annotations_->value();
}

void Editor::read_objects(StudioController& model) {
  if (!objects_)
    objects_ = model.page_objects(page_);
}

std::span<const content::EditableParagraph> Editor::read_paragraphs(StudioController& model) {
  synchronize(model);
  read_objects(model);
  if (!*objects_)
    return {};
  if (!paragraphs_)
    paragraphs_ = content::group_page_paragraphs(objects_->value());
  return *paragraphs_;
}

void Editor::deselect() {
  selected_.reset();
  subset_source_.reset();
  focus_text_ = false;
  fields_ = {};
  original_ = {};
  subtype_.clear();
}

std::optional<Element> Editor::hit(StudioController& model, content::Point point, Status* status,
                                   double slop) {
  if (tool == Tool::Paragraph) {
    const auto paragraphs = read_paragraphs(model);
    for (auto it = paragraphs.rbegin(); it != paragraphs.rend(); ++it)
      if (it->visual_bbox.contains(point))
        return Element{Element::Paragraph, it->id};
    return {};
  }
  const auto items = read_annotations(model);
  for (auto it = items.rbegin(); it != items.rend(); ++it) {
    const bool link = it->subtype == "Link";
    if ((it->flags & 34U) || (tool == Tool::Link && !link) || !annotation_hit(*it, point, slop))
      continue;
    // In editing modes the entire outlined rectangle is selectable, even
    // for a link whose activation area is limited to text quads.
    if ((!link || tool == Tool::Select) && !it->quad_rects.empty() &&
        std::ranges::none_of(it->quad_rects, [&](const auto& r) { return contains(r, point); }))
      continue;
    if (tool == Tool::Select && link) {
      if (it->destination)
        navigate(model, *it->destination);
      else if (it->uri) {
        if (supported_url(*it->uri))
          external_url = it->uri;
        if (status)
          status->set("status.link", *it->uri);
      }
      deselect();
      return {};
    }
    return Element{Element::Annotation, it->index};
  }
  if (tool == Tool::EditObject) {
    read_objects(model);
    if (*objects_) {
      const auto& objects = objects_->value();
      for (auto it = objects.rbegin(); it != objects.rend(); ++it) {
        if (it->visual_bbox.contains(point))
          return Element{it->kind == content::PageObjectKind::Text ? Element::Text : Element::Image,
                         it->id};
      }
    }
  }
  return {};
}

void Editor::refresh(StudioController& model, Element item) {
  synchronize(model);
  deselect();
  if (item.kind == Element::Annotation) {
    read_annotations(model);
    if (!*annotations_ || item.id >= annotations_->value().size())
      return;
    const auto& a = annotations_->value()[item.id];
    subtype_ = a.subtype;
    fields_.rect = {a.rect.x0, a.rect.y0, a.rect.x1, a.rect.y1};
    fields_.text = a.contents.value_or("");
    fields_.author = a.author.value_or("");
    if (subtype_ == "Link") {
      fields_.link.link_is_page = a.dest_page.has_value();
      fields_.link.uri = a.uri.value_or("");
      fields_.link.dest_page = static_cast<int>(a.dest_page.value_or(page_) + 1);
      if (a.destination)
        fields_.link.view = *a.destination;
    }
    fields_.style = {color(a.color_rgb.value_or(std::array{0., 0., 0.})),
                     static_cast<float>(a.opacity), static_cast<float>(a.border_width),
                     static_cast<float>(a.font_size)};
    fields_.points = a.callout.empty() ? a.vertices : a.callout;
    fields_.shape.endings = a.line_endings;
    fields_.shape.cloudy = static_cast<float>(a.cloudy_intensity);
    fields_.shape.fill = a.interior_color_rgb.has_value();
    if (a.interior_color_rgb)
      fields_.shape.interior = color(*a.interior_color_rgb);
    fields_.scale = a.measure;
    fields_.stamp_name = a.stamp_name;
  } else if (item.kind == Element::Paragraph) {
    const auto list = read_paragraphs(model);
    if (item.id >= list.size())
      return;
    const auto& para = list[item.id];
    fields_.rect = para.visual_bbox;
    fields_.text = para.text;
    fields_.style.color = color(para.color_rgb);
    fields_.style.size = static_cast<float>(para.font_size);
  } else {
    read_objects(model);
    if (!*objects_ || item.id >= objects_->value().size())
      return;
    const auto& obj = objects_->value()[item.id];
    fields_.rect = obj.visual_bbox;
    fields_.text = obj.text;
    fields_.style.color = color(obj.color_rgb);
    fields_.style.size = static_cast<float>(obj.font_size);
  }
  selected_ = item;
  original_ = fields_;
}

void Editor::select(StudioController& model, Element item, bool focus) {
  refresh(model, item);
  show_panel = true;
  focus_text_ = focus;
}

bool Editor::can_edit() const {
  if (!selected_)
    return false;
  if (selected_->kind != Element::Annotation)
    return true;
  return subtype_ == "Text" || subtype_ == "FreeText" || subtype_ == "Highlight" ||
         subtype_ == "Underline" || subtype_ == "StrikeOut" || subtype_ == "Ink" ||
         subtype_ == "Line" || subtype_ == "Circle" || subtype_ == "Square" ||
         subtype_ == "Stamp" || subtype_ == "Polygon" || subtype_ == "PolyLine" ||
         subtype_ == "Redact" || subtype_ == "Link";
}

bool Editor::dirty() const {
  const auto& a = fields_.style;
  const auto& b = original_.style;
  return selected_ &&
         (fields_.text != original_.text || fields_.author != original_.author ||
          fields_.link != original_.link || fields_.rect != original_.rect || a.color != b.color ||
          a.opacity != b.opacity || a.width != b.width ||
          fields_.stamp_name != original_.stamp_name || fields_.points != original_.points ||
          fields_.shape != original_.shape || fields_.scale != original_.scale ||
          a.size != b.size || fields_.font != original_.font);
}

std::string_view Editor::current_font() const {
  if (!selected_)
    return {};
  if (selected_->kind == Element::Paragraph)
    return (*paragraphs_)[selected_->id].font_name;
  if (selected_->kind == Element::Text)
    return objects_->value()[selected_->id].font_name;
  if (subtype_ == "FreeText")
    return annotations_->value()[selected_->id].font_name;
  return {};
}

std::optional<doc::FontSpec> Editor::font_for_edit() const {
  if (fields_.font || fields_.text == original_.text)
    return fields_.font;
  // A changed string may need glyphs outside a previous subset. Only use
  // locally discovered paths or a face explicitly selected by this user.
  if (subset_source_)
    return subset_source_;
  const auto name = current_font();
  if (subset_name(name)) {
    if (const auto* faces = system_fonts()) {
      const auto it =
          std::ranges::find(*faces, name.substr(7), &doc::SystemFontInfo::postscript_name);
      if (it != faces->end())
        return doc::FontSpec{doc::FontKind::System, it->display_name, it->file_path,
                             it->face_index};
    }
  }
  return {};
}

bool Editor::apply(StudioController& model, Status& status) {
  if (!dirty())
    return true;
  if (!can_edit() || model.revision() != revision_ || model.current_page() != page_)
    return false;
  const auto item = *selected_;
  const auto r = fields_.rect;
  const auto& old = original_.style;
  const auto& style = fields_.style;
  auto font = font_for_edit();
  const content::Point delta{r.x0 - original_.rect.x0, r.y0 - original_.rect.y0};
  Result<void> result;
  if (item.kind == Element::Annotation) {
    doc::AnnotationPatch patch;
    patch.font = font;
    if (r != original_.rect)
      patch.rect = doc::PageBox{r.x0, r.y0, r.x1, r.y1};
    if (fields_.text != original_.text)
      patch.contents = fields_.text;
    if (fields_.author != original_.author)
      patch.author = fields_.author;
    if (subtype_ == "Link" && fields_.link != original_.link) {
      if (fields_.link.link_is_page) {
        if (fields_.link.dest_page < 1 ||
            std::cmp_greater(fields_.link.dest_page, model.page_count())) {
          status.error({ErrorCode::NotFound, 0, "Page index out of range"});
          return false;
        }
        patch.destination = fields_.link.destination();
      } else {
        patch.uri = fields_.link.uri;
      }
    }
    if (style.color != old.color)
      patch.color_rgb = style.rgb();
    if (style.opacity != old.opacity)
      patch.opacity = style.opacity;
    if (style.width != old.width)
      patch.border_width = style.width;
    if (style.size != old.size)
      patch.font_size = style.size;
    if (fields_.stamp_name != original_.stamp_name)
      patch.stamp_name = fields_.stamp_name;
    if (fields_.points != original_.points) {
      if (subtype_ == "FreeText")
        patch.callout = fields_.points;
      else
        patch.vertices = fields_.points;
    }
    if (fields_.shape.endings != original_.shape.endings)
      patch.line_endings = fields_.shape.endings;
    if (fields_.shape.cloudy != original_.shape.cloudy)
      patch.cloudy_intensity = fields_.shape.cloudy;
    if (fields_.shape.fill &&
        (!original_.shape.fill || fields_.shape.interior != original_.shape.interior)) {
      const auto& c = fields_.shape.interior;
      patch.interior_color_rgb = std::array<double, 3>{c[0], c[1], c[2]};
    }
    patch.clear_interior = !fields_.shape.fill && original_.shape.fill;
    if (fields_.scale != original_.scale)
      patch.measure = fields_.scale;
    result = model.update_annotation(page_, item.id, std::move(patch));
  } else if (item.kind == Element::Paragraph) {
    result = model.edit_page_paragraph(
        page_, item.id, fields_.text, font,
        style.size != old.size ? std::optional<double>(style.size) : std::nullopt,
        style.color != old.color ? std::optional(style.rgb()) : std::nullopt,
        r != original_.rect ? std::optional(r) : std::nullopt);
  } else if (item.kind == Element::Image &&
             (r.width() != original_.rect.width() || r.height() != original_.rect.height())) {
    result = model.resize_page_image(page_, item.id, r);
  } else if (!font && fields_.text == original_.text && style.size == old.size &&
             style.color == old.color) {
    result = model.move_page_object(page_, item.id, delta.x, delta.y);
  } else {
    result = model.edit_page_text(
        page_, item.id, fields_.text,
        style.size != old.size ? std::optional<double>(style.size) : std::nullopt,
        style.color != old.color ? std::optional(style.rgb()) : std::nullopt, delta, font);
  }
  if (!result) {
    status.error(result.error());
    return false;
  }
  status.set("editor.updated");
  if ((item.kind == Element::Text || item.kind == Element::Paragraph) && fields_.text.empty())
    deselect();
  else {
    if (!font)
      font = std::move(subset_source_);
    refresh(model, item);
    if (font && font->kind == doc::FontKind::System)
      subset_source_ = std::move(font);
  }
  return true;
}

bool Editor::go_to_link(StudioController& model, Status& status) {
  // As with sidebar navigation, preserve a draft before changing pages.
  if (!selected_link() || !fields_.link.link_is_page || !apply(model, status))
    return false;
  return navigate(model, fields_.link.destination());
}

bool Editor::navigate(StudioController& model, doc::Destination target) {
  synchronize(model);
  if (!model.go_to_page(target.page))
    return false;
  if (target.zoom && *target.zoom > 0)
    model.set_zoom(*target.zoom);
  navigation = target;
  return true;
}

bool Editor::begin_pick() {
  if (!selected_link() || !fields_.link.link_is_page || !selected_)
    return false;
  // Page changes normally discard an inspector selection. Keep the source
  // draft separate until a click commits one undoable change or Esc restores it.
  pick_ = Pick{page_, *selected_, std::move(fields_)};
  deselect();
  reveal.reset();
  return true;
}

void Editor::finish_pick(StudioController& model, Status& status,
                         std::optional<content::Point> point) {
  auto pick = std::exchange(pick_, {});
  const auto target_page = model.current_page();
  if (!pick || model.revision() != revision_ || !model.go_to_page(pick->page))
    return;
  select(model, pick->link);
  if (!selected_link())
    return;
  fields_ = std::move(pick->draft);
  if (point) {
    auto& link = fields_.link;
    link.dest_page = static_cast<int>(target_page + 1);
    link.view = {.page = target_page,
                 .mode = doc::FitMode::XYZ,
                 .left = point->x,
                 .top = point->y,
                 .zoom = link.view.zoom};
    apply(model, status);
  }
  reveal = bounds();
}

void Editor::add(StudioController& model, doc::NewAnnotation item, Status& status) {
  const bool focus =
      tool == Tool::Callout || tool == Tool::Comment || tool == Tool::TextBox || tool == Tool::Link;
  item.color_rgb = style().rgb();
  item.opacity = style().opacity;
  item.border_width = style().width;
  item.font_size = style().size;
  if (item.subtype == "FreeText")
    item.font = text_font_;
  if (item.subtype == "Link" && !item.uri && !item.dest_page && !item.destination)
    item.dest_page = page_;
  auto ref = model.add_annotation(page_, std::move(item));
  if (!ref) {
    status.error(ref.error());
    return;
  }
  status.set("editor.added");
  synchronize(model);
  read_annotations(model);
  if (*annotations_ && !annotations_->value().empty()) {
    select(model, {Element::Annotation, annotations_->value().back().index}, focus);
    // The canvas first creates an empty text box. Retain the exact face
    // (including the TTC index) for the first actual text entered.
    if (subtype_ == "FreeText" && text_font_ && text_font_->kind == doc::FontKind::System)
      subset_source_ = text_font_;
  }
  if (focus || review_tool(tool))
    activate(Tool::EditObject);
}

void Editor::transform(StudioController& model, Rect rect, Status& status) {
  if (!can_edit())
    return;
  if (selected_->kind == Element::Text && !original_.rect.empty()) {
    const auto scale = rect.height() / original_.rect.height();
    fields_.style.size = static_cast<float>(original_.style.size * scale);
  }
  fields_.rect = rect;
  if (!apply(model, status))
    fields_ = original_;
}

void Editor::remove(StudioController& model, Element item, Status& status) {
  if (model.revision() != revision_ || model.current_page() != page_)
    return;
  auto result = item.kind == Element::Annotation  ? model.delete_annotation(page_, item.id)
                : item.kind == Element::Paragraph ? model.edit_page_paragraph(page_, item.id, "")
                                                  : model.delete_page_object(page_, item.id);
  if (!result)
    status.error(result.error());
  else {
    status.set("editor.removed");
    deselect();
  }
}

void Editor::replace_image(StudioController& model, const StudioController::Path& path,
                           Status& status) {
  if (!selected_ || model.revision() != revision_ || model.current_page() != page_)
    return;
  const auto item = *selected_;
  Result<void> result;
  if (item.kind == Element::Image)
    result = model.replace_page_image_file(page_, item.id, path);
  else if (subtype_ == "Stamp") {
    auto data = files::read_file_bytes(files::utf8(path), SecurityLimits{}.max_decompressed_bytes);
    if (!data) {
      status.error(data.error());
      return;
    }
    doc::AnnotationPatch patch;
    patch.stamp_name = "Custom";
    patch.stamp_image = std::move(data.value());
    if (fields_.stamp_name != "Custom")
      patch.contents = "";
    result = model.update_annotation(page_, item.id, std::move(patch));
  } else
    return;
  if (!result)
    status.error(result.error());
  else {
    status.set("editor.updated");
    refresh(model, item);
  }
}

bool Editor::begin_image(const StudioController::Path& path, Status& status) {
  // Preserve the selected file until placement completes, including when
  // switching tabs. Only the header is needed to size the click preview.
  auto bytes = files::read_file_bytes(files::utf8(path), SecurityLimits{}.max_decompressed_bytes);
  if (!bytes) {
    status.error(bytes.error());
    return false;
  }
  const auto size = content::detail::page_image_size(bytes.value());
  if (!size) {
    status.error(size.error());
    return false;
  }
  activate(Tool::Image);
  placement_.image = std::move(bytes.value());
  placement_.aspect = static_cast<double>(size.value().first) / size.value().second;
  return true;
}

Rect Editor::image_at(Rect paper, content::Point click) const {
  const auto width = std::min({216., paper.width() * .4, paper.height() * .4 * placement_.aspect});
  const auto height = width / placement_.aspect;
  const auto x = std::clamp(click.x, paper.x0, paper.x1 - width);
  const auto y = std::clamp(click.y, paper.y0, paper.y1 - height);
  return {x, y, x + width, y + height};
}

bool Editor::place_image(StudioController& model, Rect rect, Status& status) {
  if (tool != Tool::Image || placement_.image.empty() || !model.page_count())
    return false;
  synchronize(model);
  const auto paper = model.page_bounds(page_);
  if (rect.empty() && !paper.empty())
    rect = image_at(paper, {rect.x0, rect.y0});
  const auto result = model.insert_page_image(page_, rect, placement_.image);
  if (!result) {
    status.error(result.error());
    return false;
  }
  status.set("editor.updated");
  activate(Tool::EditObject);
  select(model, {Element::Image, result.value()});
  reveal = bounds();
  return true;
}

bool Editor::begin_stamp(const StudioController::Path& path, Status& status) {
  if (!begin_image(path, status))
    return false;
  tool = Tool::Stamp;
  show_panel = true;
  stamp = Stamp::Custom;
  return true;
}

std::string measurement_text(std::span<const doc::AnnotationPoint> points,
                             const doc::MeasureScale& measure_scale, const UiText& ui) {
  if (points.size() < 2)
    return {};
  const auto result = doc::measure_geometry(points, measure_scale);
  if (!result)
    return ui.error(result.error());
  const auto number = [&](double v) {
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), v >= 1e10 || (v != 0 && v < 0.01) ? "%.4g" : "%.2f", v);
    return std::string(buf) + " " + measure_scale.unit;
  };
  const auto& value = result.value();
  if (points.size() < 3)
    return ui.tr_fmt("measure.length", {number(value.distance)});
  return ui.tr_fmt("measure.surface", {number(value.area), number(value.perimeter)});
}

doc::AnnotationPoint callout_edge(Rect box, doc::AnnotationPoint leader) {
  const auto [x, y] = leader;
  auto edge = doc::AnnotationPoint{std::clamp(x, box.x0, box.x1), std::clamp(y, box.y0, box.y1)};
  if (box.contains(x, y)) {
    if (std::min(x - box.x0, box.x1 - x) < std::min(y - box.y0, box.y1 - y))
      edge[0] = x - box.x0 < box.x1 - x ? box.x0 : box.x1;
    else
      edge[1] = y - box.y0 < box.y1 - y ? box.y0 : box.y1;
  }
  return edge;
}

void Editor::place_review(StudioController& model, Status& status, const UiText& ui, Rect box) {
  if (model.current_page() != page_ || model.revision() != revision_ || !review_tool(tool))
    return;
  doc::NewAnnotation item;
  item.rect = {box.x0, box.y0, box.x1, box.y1};
  if (tool == Tool::Stamp) {
    item.subtype = "Stamp";
    const auto i = static_cast<std::size_t>(stamp);
    item.stamp_name = stamp_names[i];
    if (stamp == Stamp::Custom)
      item.stamp_image = placement_.image;
    else
      item.contents = ui.text(stamp_keys[i]);
  } else if (tool == Tool::Callout) {
    if (review.points.empty() || box.empty())
      return;
    item.subtype = "FreeText";
    item.contents = "";
    item.callout = review.points;
    const auto edge = callout_edge(box, item.callout.back());
    if (item.callout.size() == 1 || edge != item.callout.back())
      item.callout.push_back(edge);
    item.line_endings[0] = shapes.endings[0];
  } else if (tool == Tool::Rectangle || tool == Tool::Ellipse) {
    item.subtype = tool == Tool::Ellipse ? "Circle" : "Square";
  } else {
    item.subtype = (tool == Tool::Area || tool == Tool::Polygon) ? "Polygon"
                   : tool == Tool::PolyLine                      ? "PolyLine"
                                                                 : "Line";
    item.vertices = review.points;
    if (measure_tool(tool)) {
      item.measure = measure_scale;
      if (tool == Tool::Distance)
        item.line_endings = {doc::LineEnding::OpenArrow, doc::LineEnding::OpenArrow};
    } else if (tool != Tool::Polygon)
      item.line_endings = shapes.endings;
  }
  if (shape_tool(tool) && tool != Tool::Line && tool != Tool::Arrow) {
    if (shapes.fill) {
      const auto& c = shapes.interior;
      item.interior_color_rgb = std::array<double, 3>{c[0], c[1], c[2]};
    }
    if (tool != Tool::Callout)
      item.cloudy_intensity = shapes.cloudy;
  }
  add(model, std::move(item), status);
}

void Editor::begin_crop(const StudioController& model, Rect rect) {
  synchronize(model);
  const auto paper = model.page_bounds(page_);
  if (paper.empty())
    return;
  activate(Tool::Crop);
  if (rect.empty() || !paper.contains(rect.x0, rect.y0) || !paper.contains(rect.x1, rect.y1)) {
    const auto inset = .06 * std::min(paper.width(), paper.height());
    rect = {paper.x0 + inset, paper.y0 + inset, paper.x1 - inset, paper.y1 - inset};
  }
  placement_.rect = rect;
}

bool Editor::apply_crop(StudioController& model, Status& status, bool reset) {
  if (tool != Tool::Crop || placement_dragging() || model.revision() != revision_ ||
      model.current_page() != page_)
    return false;
  const auto result =
      reset ? model.reset_page_crop(page_) : model.crop_page(page_, placement_.rect);
  if (!result) {
    status.error(result.error());
    return false;
  }
  status.set("editor.updated");
  activate(Tool::Select);
  synchronize(model);
  return true;
}
}  // namespace vellum::studio
