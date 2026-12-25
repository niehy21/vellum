#include "vellum/doc/assembly.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>

#include "doc_util.hpp"
#include "object_crypto.hpp"
#include "outline.hpp"
#include "page_labels.hpp"
#include "page_tree.hpp"
#include "vellum/cos/serializer.hpp"

namespace vellum::doc {
using cos::CosArray;
using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using detail::allocate;
using detail::lookup;

// Only direct containers recurse. Reserve object numbers on discovery, before
// copying any children, so back edges and long sibling lists need no recursion.
class ForeignObjectCopier::Batch {
public:
  explicit Batch(ForeignObjectCopier& copier)
      : copier_(copier), src_(copier.src_), dst_(copier.dst_) {}

  Result<CosObject> run(const CosObject& object) {
    auto root = clone(object, 0);
    if (!root) {
      return root.error();
    }
    for (std::size_t i = 0; i < pending_.size(); ++i) {
      // clone() can grow pending_ and invalidate its elements.
      auto item = std::move(pending_[i].value);
      auto value = clone(item, 0);
      if (!value) {
        return value.error();
      }
      auto status = dst_.replace_object(pending_[i].dst, std::move(value.value()));
      if (!status) {
        return status.error();
      }
    }
    return root;
  }

  void rollback() {
    for (const auto& item : pending_) {
      copier_.copies_.erase(item.src);
      (void)dst_.delete_object(item.dst);
    }
  }

private:
  struct Pending {
    CosRef src;
    CosRef dst;
    CosObject value;
  };

  Result<CosObject> reference(CosRef ref) {
    if (auto it = copier_.copies_.find(ref); it != copier_.copies_.end()) {
      return CosObject(it->second);
    }
    if (copier_.copies_.size() >= src_.limits().max_object_count) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Foreign object count exceeds limit"};
    }
    auto value = src_.resolve_object(ref);
    if (!value) {
      return value.error();
    }
    // Page assembly pre-registers all selected leaves. Never drag an excluded
    // page (and its entire original tree) along through an annotation or link.
    if (copier_.selected_pages_ && value.value().is_dict()) {
      const auto type = value.value().as_dict()->get_name("Type");
      if (type == "Page" || type == "Pages") {
        return CosObject{};
      }
    }
    auto target = allocate(dst_, {});
    if (!target) {
      return target.error();
    }
    copier_.copies_.emplace(ref, target.value());
    pending_.push_back({ref, target.value(), std::move(value.value())});
    return CosObject(target.value());
  }

  Result<void> remap_destination(CosDict& dict) {
    // Turn named destinations into explicit arrays. The new catalog has no
    // source /Dests tree and the original names could collide across inputs.
    auto dest = detail::outline_destination(src_, dict, &destinations_);
    if (!dest) {
      return dest.error();
    }
    if (const auto* array = dest.value().as_array(); array && !array->elements.empty()) {
      detail::erase(dict, "A");
      auto page = array->elements.front().as_ref();
      if (auto index = array->elements.front().as_int();
          index && std::in_range<std::size_t>(*index)) {
        const auto& selected = *copier_.selected_pages_;
        auto it = selected.find(static_cast<std::size_t>(*index));
        if (it != selected.end()) {
          page = it->second;
          auto explicit_dest = *array;
          explicit_dest.elements.front() = CosObject(*page);
          dest = CosObject::make_array(std::move(explicit_dest));
        }
      }
      if (page && copier_.copies_.contains(*page)) {
        // The regular reference rewrite below will supply the new leaf reference.
        dict.set("Dest", std::move(dest.value()));
      } else {
        detail::erase(dict, "Dest");
      }
    }
    return {};
  }

  Result<CosObject> clone(const CosObject& value, std::size_t depth) {
    const auto& limits = dst_.limits();
    if (const auto ref = value.as_ref()) {
      return reference(*ref);
    }
    const auto* array = value.as_array();
    const auto* stream = value.as_stream();
    const auto* dict = stream ? &stream->dict : value.as_dict();
    if (!array && !dict) {
      if ((value.is_string() && value.as_string()->bytes.size() > limits.max_string_bytes) ||
          (value.is_name() && value.as_name()->value.size() > limits.max_string_bytes)) {
        return Error{ErrorCode::StringLimitExceeded, 0, "Foreign string exceeds limit"};
      }
      return value;
    }
    if (depth >= std::min(limits.max_nesting_depth, src_.limits().max_nesting_depth)) {
      return Error{ErrorCode::NestingDepthExceeded, 0, "Foreign object exceeds nesting limit"};
    }
    const auto size = array ? array->elements.size() : dict->entries.size();
    if (size > std::min(limits.max_container_elements, src_.limits().max_container_elements)) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Foreign container exceeds limit"};
    }
    if (array) {
      CosArray result;
      result.elements.reserve(size);
      for (const auto& element : array->elements) {
        auto child = clone(element, depth + 1);
        if (!child) {
          return child.error();
        }
        result.elements.push_back(std::move(child.value()));
      }
      return CosObject::make_array(std::move(result));
    }

    auto result = *dict;
    if (stream) {
      // raw_stream_data already decrypts. Keep the remaining filters intact,
      // including image codecs that the destination need never decode.
      auto removed = detail::remove_crypt_filter(result, src_.security_.get());
      if (!removed) {
        return removed.error();
      }
      detail::erase(result, "Length");
    } else if (copier_.selected_pages_ && (result.contains("Dest") || result.contains("A")) &&
               (result.contains("Title") || result.get_name("Subtype") == "Link")) {
      auto status = remap_destination(result);
      if (!status) {
        return status.error();
      }
    }
    for (auto& entry : result.entries) {
      if (entry.key.size() > limits.max_string_bytes) {
        return Error{ErrorCode::StringLimitExceeded, 0, "Foreign key exceeds limit"};
      }
      auto child = clone(entry.value, depth + 1);
      if (!child) {
        return child.error();
      }
      entry.value = std::move(child.value());
    }
    if (!stream) {
      return CosObject::make_dict(std::move(result));
    }
    auto data = src_.raw_stream_data(*stream);
    if (!data) {
      return data.error();
    }
    const auto raw = data.value();
    if (raw.size() > limits.max_decompressed_bytes || !std::in_range<std::int64_t>(raw.size())) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "Foreign stream exceeds byte limit"};
    }
    result.set("Length", CosObject::make_int(static_cast<std::int64_t>(raw.size())));
    return CosObject::make_stream({std::move(result), 0, raw.size(), {raw.begin(), raw.end()}});
  }

  ForeignObjectCopier& copier_;
  const Document& src_;
  Document& dst_;
  std::vector<Pending> pending_;
  detail::DestinationCache destinations_;
};

Result<CosObject> ForeignObjectCopier::copy_object(const CosObject& object) {
  Batch batch(*this);
  auto value = batch.run(object);
  if (!value) {
    batch.rollback();
  }
  return value;
}

Result<CosRef> ForeignObjectCopier::copy(CosRef src_ref) {
  auto value = copy_object(CosObject(src_ref));
  if (!value) {
    return value.error();
  }
  return *value.value().as_ref();
}

namespace detail {

class PageAssembly {
public:
  explicit PageAssembly(const Document& first)
      : dst_(Document::create_empty({ParseMode::Strict, first.limits()}, first.codecs())) {}

  Result<void> select(const Document& src, const ResolvedPage& page) {
    auto& copier = copier_for(src);
    // Preassign all targets before following cross-page links. The tree builder
    // gives repeated leaves and their annotations fresh object numbers.
    auto [target, first] = copier.copies_.try_emplace(page.info.ref);
    if (first) {
      auto ref = allocate(dst_, {});
      if (!ref) {
        return ref.error();
      }
      target->second = ref.value();
      copier.selected_pages_->emplace(page.info.index, page.info.ref);
    }
    pages_.push_back({copier, page, first});
    order_.push_back(target->second);
    return {};
  }

  Result<Document> finish(const Document* metadata) {
    for (std::size_t i = 0; i < pages_.size(); ++i) {
      const auto& [copier, page, first] = pages_[i];
      if (!first) {
        continue;
      }
      auto dict = page.dict;
      erase(dict, "Parent");
      auto value = copier.copy_object(CosObject::make_dict(std::move(dict)));
      if (!value) {
        return value.error();
      }
      auto replaced = dst_.replace_object(order_[i], std::move(value.value()));
      if (!replaced) {
        return replaced.error();
      }
    }
    auto status = rebuild_page_tree(dst_, order_);
    if (!status) {
      return status.error();
    }
    if (metadata) {
      status = import_metadata(*metadata);
      if (!status) {
        return status.error();
      }
    }
    return std::move(dst_);
  }

private:
  ForeignObjectCopier& copier_for(const Document& src) {
    auto [it, inserted] = copiers_.try_emplace(&src, src, dst_);
    if (inserted) {
      it->second.selected_pages_.emplace();
    }
    return it->second;
  }

  Result<void> import_metadata(const Document& src) {
    auto& copier = copier_for(src);
    if (const auto* info = src.trailer().get("Info")) {
      auto value = copier.copy_object(*info);
      if (!value) {
        return value.error();
      }
      dst_.set_trailer_entry("Info", std::move(value.value()));
    }
    auto old = catalog(src);
    auto root = catalog(dst_);
    if (!old || !root) {
      return !old ? old.error() : root.error();
    }
    for (auto key : {"Metadata", "Outlines"}) {
      if (const auto* entry = old.value().get(key)) {
        auto value = copier.copy_object(*entry);
        if (!value) {
          return value.error();
        }
        root.value().set(key, std::move(value.value()));
      }
    }
    if (const auto* labels = old.value().get("PageLabels")) {
      std::vector<std::optional<std::size_t>> indices(pages_.size());
      for (std::size_t i = 0; i < pages_.size(); ++i) {
        if (&pages_[i].copier == &copier) {
          indices[i] = pages_[i].page.info.index;
        }
      }
      auto remapped = remap_page_labels(src, *labels, indices);
      if (!remapped) {
        return remapped.error();
      }
      root.value().set("PageLabels", std::move(remapped.value()));
    }
    return replace_catalog(dst_, std::move(root.value()));
  }

  struct Selection {
    ForeignObjectCopier& copier;
    const ResolvedPage& page;
    bool first;
  };

  Document dst_;
  std::map<const Document*, ForeignObjectCopier> copiers_;
  std::vector<Selection> pages_;
  std::vector<CosRef> order_;
};

}  // namespace detail

Result<Document> assemble_pages(const std::vector<PageSource>& sources,
                                const Document* metadata_source) {
  if (sources.empty() || !sources.front().doc) {
    return Error{ErrorCode::SyntaxError, 0, "Expected a page source"};
  }
  detail::PageAssembly assembly(*sources.front().doc);
  std::map<const Document*, std::vector<ResolvedPage>> inputs;
  for (const auto& source : sources) {
    if (!source.doc) {
      return Error{ErrorCode::SyntaxError, 0, "Null page source"};
    }
    auto [input, inserted] = inputs.try_emplace(source.doc);
    if (inserted) {
      auto pages = resolve_pages(*source.doc);
      if (!pages) {
        return pages.error();
      }
      input->second = std::move(pages.value());
    }
    for (auto index : source.page_indices) {
      if (index >= input->second.size()) {
        return Error{ErrorCode::NotFound, 0, "Source page index out of bounds"};
      }
      auto status = assembly.select(*source.doc, input->second[index]);
      if (!status) {
        return status.error();
      }
    }
  }
  return assembly.finish(metadata_source);
}

Result<std::vector<Document>> split_pages(const Document& src, std::size_t pages_per_group) {
  if (!pages_per_group) {
    return Error{ErrorCode::SyntaxError, 0, "Page group size must be positive"};
  }
  auto pages = resolve_pages(src);
  if (!pages) {
    return pages.error();
  }
  std::vector<Document> result;
  auto remaining = std::span(pages.value());
  while (!remaining.empty()) {
    const auto count = std::min(remaining.size(), pages_per_group);
    detail::PageAssembly assembly(src);
    for (const auto& page : remaining.first(count)) {
      auto status = assembly.select(src, page);
      if (!status) {
        return status.error();
      }
    }
    auto part = assembly.finish(&src);
    if (!part) {
      return part.error();
    }
    result.push_back(std::move(part.value()));
    remaining = remaining.subspan(count);
  }
  return result;
}

namespace {

PageBox visible_box(const PageInfo& page) {
  return page.crop_box.value_or(page.media_box);
}

// Work in unrotated page coordinates. PDF /Rotate is clockwise, while
// positive rotations in the content coordinate system are counterclockwise.
Result<std::string> placement(const PageInfo& page, const PageInfo& stamp) {
  const auto from = visible_box(stamp);
  const auto to = visible_box(page);
  const auto angle = (page.rotate - stamp.rotate + 360) % 360;
  const auto w = from.x1 - from.x0;
  const auto h = from.y1 - from.y0;
  const auto width = to.x1 - to.x0;
  const auto height = to.y1 - to.y0;
  if (!(w > 0 && h > 0 && width > 0 && height > 0)) {
    return Error{ErrorCode::SyntaxError, 0, "Empty overlay rectangle"};
  }
  const bool swap = angle == 90 || angle == 270;
  const double scale = std::min(width / (swap ? h : w), height / (swap ? w : h));
  const double a = angle == 0 ? scale : angle == 180 ? -scale : 0;
  const double b = angle == 90 ? scale : angle == 270 ? -scale : 0;
  const auto x = std::midpoint(from.x0, from.x1);
  const auto y = std::midpoint(from.y0, from.y1);
  const double e = std::midpoint(to.x0, to.x1) - a * x + b * y;
  const double f = std::midpoint(to.y0, to.y1) - b * x - a * y;
  if (!(scale > 0) || !std::isfinite(scale) || !std::isfinite(e) || !std::isfinite(f)) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid overlay transform"};
  }
  std::string matrix;
  for (double component : {a, b, -b, a, e, f}) {
    matrix += cos::format_pdf_real(component);
    matrix += ' ';
  }
  return matrix;
}

Result<CosRef> make_form(Document& dst, const Document& src, const ResolvedPage& stamp,
                         ForeignObjectCopier& copier) {
  auto data = page_content_bytes(src, stamp.dict);
  if (!data) {
    return data.error();
  }
  if (data.value().size() > dst.limits().max_decompressed_bytes) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0,
                 "Overlay exceeds destination byte limit"};
  }
  CosDict form;
  form.set("Type", CosObject::make_name("XObject"));
  form.set("Subtype", CosObject::make_name("Form"));
  form.set("FormType", CosObject::make_int(1));
  form.set("BBox", detail::box_object(visible_box(stamp.info)));
  form.set("Resources", CosObject::make_dict({}));
  for (auto key : {"Resources", "Group"}) {
    if (const auto* field = stamp.dict.get(key)) {
      auto value = copier.copy_object(*field);
      if (!value) {
        return value.error();
      }
      form.set(key, std::move(value.value()));
    }
  }
  return detail::store_stream(dst, std::move(form), std::move(data.value()));
}

Result<CosRef> operators_stream(Document& doc, std::string_view text) {
  if (text.size() > doc.limits().max_decompressed_bytes) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Overlay operators exceed byte limit"};
  }
  const auto data = std::as_bytes(std::span(text));
  return detail::store_stream(doc, {}, {data.begin(), data.end()});
}

Result<void> place_form(Document& dst, ResolvedPage& page, const PageInfo& stamp,
                        CosRef form, bool underlay) {
  auto matrix = placement(page.info, stamp);
  if (!matrix) {
    return matrix.error();
  }
  // Both dictionaries may be inherited or shared with unstamped pages.
  auto resources = detail::optional_dict(dst, page.dict, "Resources");
  if (!resources) {
    return resources.error();
  }
  auto objects = detail::optional_dict(dst, resources.value(), "XObject");
  if (!objects) {
    return objects.error();
  }
  if (objects.value().entries.size() >= dst.limits().max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many XObjects"};
  }
  std::set<std::string_view> names;
  for (const auto& entry : objects.value().entries) {
    names.insert(entry.key);
  }
  std::string name;
  for (std::size_t i = 0;; ++i) {
    name = "VlmOv" + std::to_string(i);
    if (!names.contains(name)) {
      break;
    }
  }
  objects.value().set(name, CosObject(form));
  resources.value().set("XObject", CosObject::make_dict(std::move(objects.value())));
  page.dict.set("Resources", CosObject::make_dict(std::move(resources.value())));

  // Keep existing streams encoded and untouched. Separate the operators with
  // actual newlines even if the last source stream ends in a PDF comment.
  const std::string draw = "q " + matrix.value() + "cm /" + name + " Do Q\n";
  auto before = operators_stream(dst, underlay ? draw + "q\n" : "q\n");
  auto after = operators_stream(dst, underlay ? "\nQ\n" : "\nQ\n" + draw);
  if (!before || !after) {
    return !before ? before.error() : after.error();
  }
  auto contents = lookup(dst, page.dict, "Contents");
  if (!contents) {
    return contents.error();
  }
  CosArray combined;
  combined.elements.emplace_back(before.value());
  if (const auto* array = contents.value().as_array()) {
    combined.elements.insert(combined.elements.end(), array->elements.begin(),
                             array->elements.end());
  } else if (contents.value().is_stream()) {
    combined.elements.push_back(*page.dict.get("Contents"));
  } else if (!contents.value().is_null()) {
    return Error{ErrorCode::SyntaxError, 0, "Expected page content stream or array"};
  }
  combined.elements.emplace_back(after.value());
  if (combined.elements.size() > dst.limits().max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many page content streams"};
  }
  page.dict.set("Contents", CosObject::make_array(std::move(combined)));
  return dst.replace_object(page.info.ref, CosObject::make_dict(page.dict));
}

}  // namespace

Result<void> apply_overlay(Document& dst, const Document& stamp_doc, const OverlayOptions& opts) {
  auto pages = resolve_pages(dst);
  auto stamps = resolve_pages(stamp_doc);
  if (!pages || !stamps) {
    return !pages ? pages.error() : stamps.error();
  }
  const auto target_count = pages.value().size();
  const auto stamp_count = stamps.value().size();
  if (!stamp_count ||
      std::ranges::any_of(opts.to_pages, [=](auto i) { return i >= target_count; }) ||
      std::ranges::any_of(opts.from_pages, [=](auto i) { return i >= stamp_count; })) {
    return Error{ErrorCode::NotFound, 0, "Overlay page index out of bounds or no stamp pages"};
  }
  const auto to = opts.to_pages.empty() ? target_count : opts.to_pages.size();
  const auto from = opts.from_pages.empty() ? stamp_count : opts.from_pages.size();

  // Stage the entire edit: a bad later stamp must not leave earlier pages
  // changed. This also keeps the input stable for self-overlays.
  auto staged = dst;
  ForeignObjectCopier copier(stamp_doc, staged);
  std::map<std::size_t, CosRef> forms;
  for (std::size_t i = 0; i < to && (opts.repeat_last || i < from); ++i) {
    auto target = opts.to_pages.empty() ? i : opts.to_pages[i];
    auto source = std::min(i, from - 1);
    if (!opts.from_pages.empty()) {
      source = opts.from_pages[source];
    }
    const auto& stamp = stamps.value()[source];
    auto [form, inserted] = forms.try_emplace(source);
    if (inserted) {
      auto ref = make_form(staged, stamp_doc, stamp, copier);
      if (!ref) {
        return ref.error();
      }
      form->second = ref.value();
    }
    auto status =
        place_form(staged, pages.value()[target], stamp.info, form->second, opts.underlay);
    if (!status) {
      return status.error();
    }
  }
  dst = std::move(staged);
  return {};
}

}  // namespace vellum::doc
