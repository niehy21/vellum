#include "vellum/content/extractor.hpp"

#include <algorithm>
#include <cmath>
#include <string_view>
#include <utility>

#include "../doc/annotations_internal.hpp"
#include "../doc/doc_util.hpp"
#include "../doc/field_appearance.hpp"
#include "../doc/layers_internal.hpp"
#include "text_position.hpp"
#include "vellum/content/font.hpp"
#include "vellum/doc/pages.hpp"

namespace vellum::content {
namespace {

struct Budget {
  std::size_t glyphs;
  std::size_t bytes;
};

// Page-local state. The interpreter owns Tm, Tlm and all graphics/Form stacks.
// Only the displacement within a single show is accumulated here.
class PageSink final : public IContentSink {
public:
  PageSink(FontCache& fonts, const ExtractOptions& opts, const SecurityLimits& limits,
           Budget& budget, PageText& page, Matrix3x2 visual)
      : fonts_(fonts),
        opts_(opts),
        limits_(limits),
        budget_(budget),
        page_(page),
        visual_(visual) {}

  Result<Point> show_text(const ContentOp& op, const InterpreterState& state) override;
  Result<void> appearances(const cos::CosDict& page);

  Result<bool> optional_content_visible(const cos::CosObject& membership) override {
    return layers_.visible(membership);
  }

  void on_operator(const ContentOp& op, const InterpreterState&) override {
    if (!form_depth_)
      source_offset_ = op.begin_offset;
    if (ops_left_) {
      --ops_left_;
    }
  }

  void on_begin_form_xobject(std::string_view, cos::CosRef, const cos::CosStream&,
                             const InterpreterState&) override {
    ++form_depth_;
  }
  void on_end_form_xobject(std::string_view, cos::CosRef, const cos::CosStream&,
                           const InterpreterState&) override {
    --form_depth_;
  }

  Result<FormBytes> decode_form(const doc::Document& doc, cos::CosRef ref,
                                const cos::CosStream& stream) override {
    auto bytes = IContentSink::decode_form(doc, ref, stream);
    if (bytes) {
      if (bytes.value()->size() > form_bytes_left_) {
        return Error{ErrorCode::DecompressionLimitExceeded, 0, "Content byte limit exceeded"};
      }
      form_bytes_left_ -= bytes.value()->size();
    }
    return bytes;
  }

  void on_begin_marked_content(const MarkedContentFrame& frame,
                               const InterpreterState& state) override {
    // Outermost replacement wins, including an empty replacement. Only retain
    // its depth: frame references can be invalidated by nested BDC operators.
    if (frame.actual_text && !actual_depth_) {
      actual_depth_ = state.marked_content.size();
      replaced_ = false;
    }
  }

  void on_end_marked_content(const MarkedContentFrame&, const InterpreterState& state) override {
    if (actual_depth_ == state.marked_content.size()) {
      actual_depth_ = 0;
      replaced_ = false;
    }
  }

private:
  Result<void> emit(TextGlyph glyph, std::string_view text, std::string_view name,
                    std::size_t first);

  FontCache& fonts_;
  const ExtractOptions& opts_;
  const SecurityLimits& limits_;
  Budget& budget_;
  PageText& page_;
  Matrix3x2 visual_;
  doc::detail::OptionalContent layers_{fonts_.document(), opts_.layer_overrides};
  std::size_t actual_depth_ = 0;
  std::size_t form_depth_ = 0, source_offset_ = 0;
  bool replaced_ = false;
  std::size_t ops_left_ = std::min(opts_.interpret.max_content_ops, limits_.max_content_ops);
  std::size_t form_bytes_left_ = limits_.max_decompressed_bytes;
  std::optional<Rect> clip_ = opts_.clip_to_crop_box
                                  ? std::optional(Rect{0, 0, page_.page_width, page_.page_height})
                                  : std::nullopt;
};

// Use the actual appearance rather than estimating glyph positions from
// /Contents. Keep the shared text, operator and stream budgets across boxes.
Result<void> PageSink::appearances(const cos::CosDict& page) {
  const auto& doc = fonts_.document();
  using doc::detail::lookup;
  auto entries = lookup(doc, page, "Annots");
  if (!entries) {
    return entries.error();
  }
  const auto* list = entries.value().as_array();
  if (!list) {
    return {};
  }
  if (list->elements.size() > limits_.max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many page annotations"};
  }
  auto resources = lookup(doc, page, "Resources");
  if (!resources) {
    return resources.error();
  }
  const cos::CosDict empty;
  const auto* scope = resources.value().as_dict();
  const auto crop = clip_;
  const auto read = [&](const cos::CosObject& entry) -> Result<void> {
    auto value = doc.dereference(entry);
    if (!value) {
      return value.error();
    }
    const auto* dict = value.value().as_dict();
    if (!dict || !dict->contains("AP")) {
      return {};
    }
    if (const auto* oc = dict->get("OC")) {
      auto visible = layers_.visible(*oc);
      if (!visible) {
        return visible.error();
      }
      if (!visible.value()) {
        return {};
      }
    }
    auto type = lookup(doc, *dict, "Subtype");
    if (!type) {
      return type.error();
    }
    const auto* subtype = type.value().as_name();
    if (!subtype || !((opts_.include_free_text && subtype->value == "FreeText") ||
                      (opts_.include_form_fields && subtype->value == "Widget"))) {
      return {};
    }
    auto flags = lookup(doc, *dict, "F");
    if (!flags) {
      return flags.error();
    }
    if (flags.value().as_int().value_or(0) & (2 | 32)) {  // Hidden or NoView.
      return {};
    }
    auto normal = doc::detail::normal_appearance(doc, *dict);
    auto box = doc::detail::appearance_box(doc, *dict, "Rect");
    if (!normal || !box) {
      return !normal ? normal.error() : box.error();
    }
    const auto [x0, y0, x1, y1] = box.value();
    const Rect rect{x0, y0, x1, y1};
    if (normal.value().is_null() || rect.empty()) {
      return {};
    }
    auto clip = visual_.transform_rect(rect);
    if (crop) {
      if (!clip.intersects(*crop)) {
        return {};
      }
      clip = {std::max(clip.x0, crop->x0), std::max(clip.y0, crop->y0), std::min(clip.x1, crop->x1),
              std::min(clip.y1, crop->y1)};
    }
    clip_ = clip;
    actual_depth_ = 0;
    replaced_ = false;
    auto options = opts_.interpret;
    options.max_content_ops = ops_left_;
    return ContentInterpreter::interpret_appearance(doc, normal.value(), scope ? *scope : empty,
                                                    rect, 1, *this, options);
  };
  for (const auto& entry : list->elements) {
    const auto glyphs = page_.glyphs.size(), spans = page_.spans.size();
    if (auto result = read(entry); !result) {
      if (!doc::detail::recover_annotation(doc, result.error())) {
        return result;
      }
      page_.glyphs.resize(glyphs);
      page_.spans.resize(spans);
    }
  }
  return {};
}

Result<void> PageSink::emit(TextGlyph glyph, std::string_view text, std::string_view name,
                            std::size_t first) {
  auto& box = glyph.bbox;
  if (!std::isfinite(box.x0) || !std::isfinite(box.x1) || !std::isfinite(box.y0) ||
      !std::isfinite(box.y1) || !std::isfinite(glyph.baseline_origin.x) ||
      !std::isfinite(glyph.baseline_origin.y) || !std::isfinite(glyph.font_size) ||
      !std::isfinite(glyph.space_width) || !std::isfinite(glyph.advance) ||
      !std::isfinite(glyph.char_spacing)) {
    return detail::invalid_geometry();
  }
  if (clip_) {
    // Keep zero-width glyphs (e.g. combining marks) inside the visible area.
    const auto clip = *clip_;
    if (box.x1 <= clip.x0 || box.y1 <= clip.y0 || box.x0 >= clip.x1 || box.y0 >= clip.y1) {
      return {};
    }
    box = {std::max(clip.x0, box.x0), std::max(clip.y0, box.y0), std::min(clip.x1, box.x1),
           std::min(clip.y1, box.y1)};
  }

  if (replaced_) {
    // Keep the first visible glyph's style and baseline, the union of all
    // bounds and the end position along that baseline, even across Forms.
    auto& prior = page_.glyphs.back();
    prior.bbox = prior.bbox.union_with(box);
    page_.spans.back().bbox = prior.bbox;
    const auto dx =
        glyph.baseline_origin.x - prior.baseline_origin.x + glyph.advance * glyph.direction.x;
    const auto dy =
        glyph.baseline_origin.y - prior.baseline_origin.y + glyph.advance * glyph.direction.y;
    const double end = dx * prior.direction.x + dy * prior.direction.y;
    if (!std::isfinite(end)) {
      return detail::invalid_geometry();
    }
    prior.advance = std::max(prior.advance, end);
    prior.char_spacing = glyph.char_spacing;
    return {};
  }

  if (page_.glyphs.size() >= limits_.max_container_elements || !budget_.glyphs) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many extracted glyphs"};
  }
  if (text.size() > budget_.bytes || name.size() > budget_.bytes - text.size()) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Extracted text exceeds byte limit"};
  }
  --budget_.glyphs;
  budget_.bytes -= text.size() + name.size();

  if (page_.glyphs.size() == first) {
    page_.spans.push_back({{}, box, std::string(name), glyph.font_size, first, 0});
  }
  auto& span = page_.spans.back();
  span.bbox = span.bbox.union_with(box);
  span.utf8_text.append(text);
  ++span.glyph_count;
  glyph.font_name = name;
  glyph.source_offset = source_offset_;
  glyph.utf8 = text;
  glyph.is_space = text == " ";
  page_.glyphs.push_back(std::move(glyph));
  replaced_ = actual_depth_ != 0;
  return {};
}

Result<Point> PageSink::show_text(const ContentOp& op, const InterpreterState& state) {
  const auto& ts = state.graphics.text_state;
  auto selected = detail::selected_font(fonts_, state);
  if (!selected) {
    return selected.error();
  }
  const auto& font = *selected.value();
  const auto& metrics = font.metrics();
  const auto& name = metrics.base_font.empty() ? ts.font_name : metrics.base_font;
  const auto* actual =
      actual_depth_ ? &*state.marked_content[actual_depth_ - 1].actual_text : nullptr;
  const bool visible =
      state.visible() &&
      (ts.render_mode != 3 || opts_.include_invisible_text ||
       std::ranges::any_of(state.marked_content,
                           [](const auto& frame) { return frame.tag == "VellumOCR"; })) &&
      (!actual || !actual->empty());
  const auto first = page_.glyphs.size();
  return detail::position_text(font, op, state, visual_,
                               [&](TextGlyph glyph, const DecodedGlyph& code, std::size_t,
                                   std::size_t, double) -> Result<void> {
                                 if (!visible) {
                                   return {};
                                 }
                                 return emit(std::move(glyph), actual ? *actual : code.utf8, name,
                                             first);
                               });
}

Result<PageText> extract(const doc::Document& document, const doc::ResolvedPage& source,
                         const ExtractOptions& opts, FontCache& fonts, Budget& budget) {
  const auto& info = source.info;
  const auto box = info.crop_box.value_or(info.media_box);
  PageText page;
  page.page_index = info.index;
  page.page_width = box.x1 - box.x0;
  page.page_height = box.y1 - box.y0;
  if (!std::isfinite(page.page_width) || !std::isfinite(page.page_height)) {
    return detail::invalid_geometry();
  }
  if (info.rotate == 90 || info.rotate == 270) {
    std::swap(page.page_width, page.page_height);
  }
  PageSink sink(fonts, opts, document.limits(), budget, page,
                detail::visual_transform(box, info.rotate));
  auto result = ContentInterpreter::interpret_resolved_page(document, source, sink, opts.interpret);
  if (result && (opts.include_free_text || opts.include_form_fields)) {
    result = sink.appearances(source.dict);
  }
  if (!result) {
    return result.error();
  }
  return page;
}

}  // namespace

Result<PageText> TextExtractor::extract_page(const doc::Document& document, std::size_t page_index,
                                             ExtractOptions opts, FontCache* font_cache) const {
  auto page = doc::resolve_page(document, page_index);
  if (!page) {
    return page.error();
  }
  FontCache local(document);
  auto& fonts = font_cache && &font_cache->document() == &document ? *font_cache : local;
  Budget budget{document.limits().max_object_count, document.limits().max_decompressed_bytes};
  return extract(document, page.value(), opts, fonts, budget);
}

Result<std::vector<PageText>> TextExtractor::extract_document(
    const doc::Document& document, std::span<const std::size_t> page_indices, ExtractOptions opts,
    FontCache* font_cache) const {
  auto pages = doc::resolve_pages(document);
  if (!pages) {
    return pages.error();
  }
  const auto count = page_indices.empty() ? pages.value().size() : page_indices.size();
  if (count > document.limits().max_object_count) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many selected pages"};
  }
  FontCache local(document);
  auto& fonts = font_cache && &font_cache->document() == &document ? *font_cache : local;
  Budget budget{document.limits().max_object_count, document.limits().max_decompressed_bytes};
  std::vector<PageText> result;
  for (std::size_t i = 0; i < count; ++i) {
    const auto index = page_indices.empty() ? i : page_indices[i];
    if (index >= pages.value().size()) {
      return Error{ErrorCode::NotFound, 0, "Page index out of range"};
    }
    auto page = extract(document, pages.value()[index], opts, fonts, budget);
    if (!page) {
      return page.error();
    }
    result.push_back(std::move(page.value()));
  }
  return result;
}

}  // namespace vellum::content
