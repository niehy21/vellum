#include <algorithm>
#include <cmath>
#include <utility>

#include "../../../src/common/files.hpp"
#include "../../../src/content/text_position.hpp"
#include "studio_controller.hpp"

namespace vellum::studio {
namespace {

content::Matrix3x2 visual(const doc::PageInfo& page) {
  return content::detail::visual_transform(page.crop_box.value_or(page.media_box), page.rotate);
}

doc::PageBox transform(const content::Matrix3x2& m, const doc::PageBox& box) {
  // Preserve invalid geometry for validation by the annotation writer.
  if (!(box.x1 > box.x0 && box.y1 > box.y0))
    return box;
  const auto r = m.transform_rect({box.x0, box.y0, box.x1, box.y1});
  return {r.x0, r.y0, r.x1, r.y1};
}

void transform(const content::Matrix3x2& m, std::vector<doc::PageBox>& quads) {
  for (auto& box : quads) box = transform(m, box);
}

void transform(const content::Matrix3x2& m, doc::AnnotationPath& points) {
  for (auto& [x, y] : points) {
    const auto p = m.transform_point(x, y);
    x = p.x;
    y = p.y;
  }
}

void transform(const content::Matrix3x2& m, doc::InkStrokes& strokes) {
  for (auto& stroke : strokes) transform(m, stroke);
}

Error missing_page() {
  return {ErrorCode::NotFound, 0, "Page index out of range"};
}

void transform_view(const content::Matrix3x2& m, doc::Destination& dest, bool to_pdf) {
  using Mode = doc::FitMode;
  if (dest.mode == Mode::FitR) {
    const auto rect = m.transform_rect({*dest.left, *dest.top, *dest.right, *dest.bottom});
    dest.left = rect.x0;
    dest.right = rect.x1;
    dest.top = to_pdf ? rect.y1 : rect.y0;
    dest.bottom = to_pdf ? rect.y0 : rect.y1;
    return;
  }

  // A quarter turn exchanges the axes, including any unspecified coordinate.
  // Apply the translation only to known operands so null never becomes zero.
  const bool swap = m.a == 0;
  if (swap) {
    std::swap(dest.left, dest.top);
    switch (dest.mode) {
      case Mode::FitH:
        dest.mode = Mode::FitV;
        break;
      case Mode::FitV:
        dest.mode = Mode::FitH;
        break;
      case Mode::FitBH:
        dest.mode = Mode::FitBV;
        break;
      case Mode::FitBV:
        dest.mode = Mode::FitBH;
        break;
      default:
        break;
    }
  }
  if (dest.left)
    dest.left = *dest.left * (swap ? m.c : m.a) + m.e;
  if (dest.top)
    dest.top = *dest.top * (swap ? m.b : m.d) + m.f;
}

Result<void> pdf_destination(std::optional<doc::Destination>& target,
                             std::span<const doc::PageInfo> pages) {
  if (!target)
    return {};
  if (target->page >= pages.size())
    return missing_page();
  if (target->mode == doc::FitMode::FitR &&
      !(target->left && target->right && target->top && target->bottom &&
        *target->left < *target->right && *target->top < *target->bottom))
    return Error{ErrorCode::SyntaxError, 0, "Invalid link destination"};
  const auto m = visual(pages[target->page]).invert();
  if (!m)
    return Error{ErrorCode::SyntaxError, 0, "Invalid page box coordinate"};
  transform_view(*m, *target, true);
  return {};
}

}  // namespace

void StudioController::visual_destination(std::optional<doc::Destination>& destination) const {
  if (destination && destination->page < pages_.size())
    transform_view(visual(pages_[destination->page]), *destination, false);
}

template <class F>
auto StudioController::edit_page(std::size_t page, F change)
    -> decltype(change(std::declval<doc::Document&>())) {
  if (page >= page_count())
    return missing_page();
  return edit_document(std::move(change));
}

Result<std::vector<doc::AnnotationInfo>> StudioController::annotations(std::size_t page) const {
  if (page >= page_count())
    return missing_page();
  auto items = doc::list_annotations(*document_, page);
  if (!items)
    return items.error();
  const auto m = visual(pages_[page]);
  for (auto& item : items.value()) {
    item.rect = transform(m, item.rect);
    transform(m, item.quad_rects);
    transform(m, item.ink_strokes);
    transform(m, item.vertices);
    transform(m, item.callout);
    if (item.text_box)
      item.text_box = transform(m, *item.text_box);
    visual_destination(item.destination);
  }
  return items;
}

Result<cos::CosRef> StudioController::add_annotation(std::size_t page, doc::NewAnnotation item) {
  return edit_page(page, [&](doc::Document& draft) -> Result<cos::CosRef> {
    const auto m = visual(pages_[page]).invert();
    if (!m)
      return Error{ErrorCode::SyntaxError, 0, "Invalid page box coordinate"};
    item.rotation = pages_[page].rotate;
    item.rect = transform(*m, item.rect);
    transform(*m, item.quad_rects);
    transform(*m, item.ink_strokes);
    transform(*m, item.vertices);
    transform(*m, item.callout);
    if (item.text_box)
      item.text_box = transform(*m, *item.text_box);
    if (auto result = pdf_destination(item.destination, pages_); !result)
      return result.error();
    return doc::add_annotation(draft, page, item);
  });
}

Result<void> StudioController::update_annotation(std::size_t page, std::size_t index,
                                                 doc::AnnotationPatch patch) {
  return edit_page(page, [&](doc::Document& draft) -> Result<void> {
    const auto m = visual(pages_[page]).invert();
    if (!m)
      return Error{ErrorCode::SyntaxError, 0, "Invalid page box coordinate"};
    if (patch.rect)
      patch.rect = transform(*m, *patch.rect);
    if (patch.quad_rects)
      transform(*m, *patch.quad_rects);
    if (patch.vertices)
      transform(*m, *patch.vertices);
    if (patch.callout)
      transform(*m, *patch.callout);
    if (patch.text_box)
      patch.text_box = transform(*m, *patch.text_box);
    if (patch.ink_strokes)
      transform(*m, *patch.ink_strokes);
    if (auto result = pdf_destination(patch.destination, pages_); !result)
      return result.error();
    return doc::update_annotation(draft, page, index, patch);
  });
}

Result<void> StudioController::delete_annotation(std::size_t page, std::size_t index) {
  return edit_page(page, [&](doc::Document& draft) -> Result<void> {
    auto removed = doc::remove_annotations(
        draft, page, [index](const doc::AnnotationInfo& item) { return item.index == index; });
    if (!removed)
      return removed.error();
    if (!removed.value())
      return Error{ErrorCode::NotFound, 0, "Annotation index out of range"};
    return {};
  });
}

Result<std::vector<content::EditablePageObject>> StudioController::page_objects(
    std::size_t page) const {
  if (page >= page_count())
    return missing_page();
  return content::list_page_objects(*document_, page);
}

Result<std::vector<content::EditableParagraph>> StudioController::page_paragraphs(
    std::size_t page) const {
  if (page >= page_count())
    return missing_page();
  return content::list_page_paragraphs(*document_, page);
}

Result<void> StudioController::edit_page_paragraph(std::size_t page, std::size_t id,
                                                   std::string_view text,
                                                   std::optional<doc::FontSpec> font,
                                                   std::optional<double> size,
                                                   std::optional<std::array<double, 3>> color,
                                                   std::optional<content::Rect> rect) {
  return edit_page(page, [&](doc::Document& draft) {
    return content::edit_page_paragraph(draft, page, id, text, std::move(font), size, color, rect);
  });
}

Result<void> StudioController::move_page_object(std::size_t page, std::size_t id, double dx,
                                                double dy) {
  return edit_page(page, [&](doc::Document& draft) {
    return content::move_page_object(draft, page, id, dx, dy);
  });
}

Result<void> StudioController::resize_page_image(std::size_t page, std::size_t id,
                                                 content::Rect rect) {
  return edit_page(page, [&](doc::Document& draft) {
    return content::resize_page_image(draft, page, id, rect);
  });
}

Result<void> StudioController::replace_page_image_file(std::size_t page, std::size_t id,
                                                       const Path& path) {
  if (page >= page_count())
    return missing_page();
  auto data = files::read_file_bytes(files::utf8(path), document_->limits().max_decompressed_bytes);
  if (!data)
    return data.error();
  return edit_page(page, [&](doc::Document& draft) {
    return content::replace_page_image(draft, page, id, data.value());
  });
}

Result<std::size_t> StudioController::insert_page_image(std::size_t page, content::Rect rect,
                                                        std::span<const std::byte> bytes) {
  return edit_page(page, [&](doc::Document& draft) {
    return content::insert_page_image(draft, page, rect, bytes);
  });
}

Result<std::size_t> StudioController::insert_page_image_file(std::size_t page, content::Rect rect,
                                                             const Path& path) {
  if (page >= page_count())
    return missing_page();
  auto data = files::read_file_bytes(files::utf8(path), document_->limits().max_decompressed_bytes);
  if (!data)
    return data.error();
  return insert_page_image(page, rect, data.value());
}

Result<std::array<double, 4>> StudioController::to_pdf_rect(std::size_t page,
                                                            content::Rect area) const {
  if (page >= page_count())
    return missing_page();
  const auto bounds = page_bounds(page);
  const auto to_pdf = visual(pages_[page]).invert();
  if (!to_pdf || area.empty() || !bounds.contains(area.x0, area.y0) ||
      !bounds.contains(area.x1, area.y1))
    return Error{ErrorCode::SyntaxError, 0, "Invalid page box coordinate"};
  const auto r = to_pdf->transform_rect(area);
  return std::array{r.x0, r.y0, r.x1, r.y1};
}

Result<void> StudioController::crop_page(std::size_t page, content::Rect visual_crop) {
  auto box = to_pdf_rect(page, visual_crop);
  if (!box)
    return box.error();
  const auto [x0, y0, x1, y1] = box.value();
  return set_crop_box(page, {x0, y0, x1, y1});
}

Result<void> StudioController::reset_page_crop(std::size_t page) {
  if (page >= page_count())
    return missing_page();
  // An explicit CropBox overrides any inherited crop on an ancestor.
  return set_crop_box(page, pages_[page].media_box);
}

Result<void> StudioController::edit_page_text(std::size_t page, std::size_t id,
                                              std::string_view text, std::optional<double> size,
                                              std::optional<std::array<double, 3>> color,
                                              std::optional<content::Point> delta,
                                              std::optional<doc::FontSpec> font) {
  return edit_page(page, [&](doc::Document& draft) {
    return content::edit_page_text(draft, page, id, text, size, color, delta, std::move(font));
  });
}

Result<void> StudioController::delete_page_object(std::size_t page, std::size_t id) {
  return edit_page(
      page, [&](doc::Document& draft) { return content::delete_page_object(draft, page, id); });
}

}  // namespace vellum::studio
