#include "vellum/doc/pages.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>

#include "doc_util.hpp"
#include "page_labels.hpp"
#include "page_tree.hpp"

namespace vellum::doc {
namespace {

using cos::CosArray;
using cos::CosDict;
using cos::CosObject;
using cos::CosRef;

// Return a zero-based index. from_chars rejects signs and skips no whitespace.
Result<std::size_t> endpoint(std::string_view token, std::size_t count, std::size_t offset) {
  if (token == "z" && count) {
    return count - 1;
  }
  const bool reverse = token.starts_with('r');
  if (reverse) {
    token.remove_prefix(1);
  }
  std::size_t n = 0;
  if (!token.empty()) {
    const auto* end = token.data() + token.size();
    const auto [ptr, ec] = std::from_chars(token.data(), end, n);
    if (ec == std::errc{} && ptr == end && n > 0 && n <= count) {
      return reverse ? count - n : n - 1;
    }
  }
  return Error{ErrorCode::SyntaxError, offset, "Invalid or out-of-range page number"};
}

int normalize(std::int64_t angle) {
  return static_cast<int>((angle % 360 + 360) % 360);
}

Result<void> validate_box(PageBox box) {
  if (!(box.x0 < box.x1 && box.y0 < box.y1) || !std::isfinite(box.x1 - box.x0) ||
      !std::isfinite(box.y1 - box.y0)) {
    return Error{ErrorCode::SyntaxError, 0, "Expected a finite page box of positive size"};
  }
  return {};
}

}  // namespace

Result<PageBox> detail::read_box(const Document& doc, const CosObject& value) {
  const auto* array = value.as_array();
  if (!array || array->elements.size() != 4) {
    return Error{ErrorCode::SyntaxError, 0, "Expected four page box coordinates"};
  }
  std::array<double, 4> coords{};
  for (std::size_t i = 0; i < coords.size(); ++i) {
    auto coordinate = doc.dereference(array->elements[i]);
    if (!coordinate) {
      return coordinate.error();
    }
    const auto number = coordinate.value().as_number();
    if (!number || !std::isfinite(*number)) {
      return Error{ErrorCode::SyntaxError, 0, "Invalid page box coordinate"};
    }
    coords[i] = *number;
  }
  // PDF rectangles can be specified by either pair of opposite corners.
  return PageBox{std::min(coords[0], coords[2]), std::min(coords[1], coords[3]),
                 std::max(coords[0], coords[2]), std::max(coords[1], coords[3])};
}

namespace {

constexpr std::array<std::string_view, 4> inherited_keys = {"Resources", "MediaBox", "CropBox",
                                                            "Rotate"};

struct Attributes {
  CosDict values;
  std::optional<PageBox> media;
  std::optional<PageBox> crop;
  int rotate = 0;

  Result<void> update(const Document& doc, const CosDict& dict) {
    for (const auto key : inherited_keys) {
      const auto* value = dict.get(key);
      if (!value) {
        continue;
      }
      auto direct = doc.dereference(*value);
      if (!direct) {
        return direct.error();
      }
      if (direct.value().is_null()) {
        continue;
      }
      if (key == "Resources") {
        if (!direct.value().as_dict()) {
          return Error{ErrorCode::SyntaxError, 0, "Expected /Resources dictionary"};
        }
      } else if (key == "Rotate") {
        const auto angle = direct.value().as_int();
        if (!angle || *angle % 90 != 0) {
          return Error{ErrorCode::SyntaxError, 0, "Invalid page /Rotate"};
        }
        rotate = normalize(*angle);
      } else {
        auto box = detail::read_box(doc, direct.value());
        if (!box) {
          return box.error();
        }
        (key == "MediaBox" ? media : crop) = box.value();
      }
      // Keep the original object, including any indirect reference, for edits.
      values.set(std::string(key), *value);
    }
    return {};
  }
};

using Edits = std::vector<std::pair<CosRef, CosDict>>;

// Keep only the active path's /Kids arrays and effective attributes. A page
// tree node has one parent, so revisiting any node is invalid even off-path.
template <typename Visit>
Result<std::size_t> walk_pages(const Document& doc, Visit visit, Edits* parents = nullptr) {
  auto catalog = detail::catalog(doc);
  if (!catalog) {
    return catalog.error();
  }
  const auto* root = catalog.value().get("Pages");
  if (!root || !root->is_ref()) {
    return Error{ErrorCode::SyntaxError, 0, "Missing or invalid catalog /Pages reference"};
  }
  struct Frame {
    CosObject kids;
    Attributes attributes;
    std::size_t next = 0;
  };
  std::vector<Frame> path;
  std::set<CosRef> seen;
  std::size_t index = 0;
  auto ref = *root->as_ref();
  for (;;) {
    if (path.size() > doc.limits().max_nesting_depth) {
      return Error{ErrorCode::NestingDepthExceeded, 0, "Page tree depth exceeded"};
    }
    if (!seen.insert(ref).second) {
      return Error{ErrorCode::CycleDetected, 0, "Repeated reference in page tree /Kids"};
    }
    if (seen.size() > doc.limits().max_object_count) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Page tree object count exceeded"};
    }
    auto node = doc.dereference(CosObject(ref));
    if (!node) {
      return node.error();
    }
    const auto* dict = node.value().as_dict();
    if (!dict) {
      return Error{ErrorCode::SyntaxError, 0, "Expected page tree dictionary"};
    }
    Attributes attrs = path.empty() ? Attributes{} : path.back().attributes;
    auto status = attrs.update(doc, *dict);
    if (!status) {
      return status.error();
    }
    const auto type = dict->get_name("Type");
    if (type == "Pages") {
      auto kids = detail::lookup(doc, *dict, "Kids");
      if (!kids) {
        return kids.error();
      }
      const auto* array = kids.value().as_array();
      if (!array) {
        return Error{ErrorCode::SyntaxError, 0, "Expected page tree /Kids array"};
      }
      if (array->elements.size() > doc.limits().max_container_elements ||
          array->elements.size() > doc.limits().max_object_count) {
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Page tree /Kids limit exceeded"};
      }
      if (parents &&
          std::ranges::any_of(inherited_keys, [dict](auto key) { return dict->contains(key); })) {
        parents->emplace_back(ref, *dict);
      }
      path.push_back({std::move(kids.value()), std::move(attrs)});
    } else if (type == "Page" && !path.empty()) {
      if (!attrs.media) {
        return Error{ErrorCode::SyntaxError, 0, "Missing page /MediaBox"};
      }
      visit(PageInfo{index++, ref, *attrs.media, attrs.crop, attrs.rotate}, *dict, attrs.values);
    } else {
      return Error{ErrorCode::SyntaxError, 0, "Invalid page tree node type"};
    }

    while (!path.empty() && path.back().next == path.back().kids.as_array()->elements.size()) {
      path.pop_back();
    }
    if (path.empty()) {
      return index;
    }
    auto& parent = path.back();
    const auto child = parent.kids.as_array()->elements[parent.next++].as_ref();
    if (!child) {
      return Error{ErrorCode::SyntaxError, 0, "Page tree /Kids must be indirect references"};
    }
    ref = *child;
  }
}

Result<std::vector<ResolvedPage>> collect_pages(const Document& doc, Edits* parents) {
  std::vector<ResolvedPage> pages;
  auto count = walk_pages(
      doc,
      [&](PageInfo info, const CosDict& dict, const CosDict& attrs) {
        auto& page = pages.emplace_back(ResolvedPage{info, dict});
        for (const auto& entry : attrs.entries) {
          page.dict.set(entry.key, entry.value);
        }
      },
      parents);
  if (!count) {
    return count.error();
  }
  return pages;
}

// Single-page edits leave any unrelated inherited attributes on the ancestors.
Result<ResolvedPage> page_at(const Document& doc, std::size_t index, bool inherit = false) {
  ResolvedPage page;
  auto count = walk_pages(doc, [&](PageInfo info, const CosDict& dict, const CosDict& attrs) {
    if (info.index == index) {
      page = {info, dict};
      if (inherit) {
        for (const auto& entry : attrs.entries) {
          page.dict.set(entry.key, entry.value);
        }
      }
    }
  });
  if (!count) {
    return count.error();
  }
  if (index >= count.value()) {
    return Error{ErrorCode::NotFound, 0, "Page index out of range"};
  }
  return page;
}

// An annotation belongs to one page. Keep appearance streams and other
// resources shared, but retarget /P and links between annotations on this page.
Result<void> duplicate_annotations(Document& doc, CosDict& page, CosRef owner) {
  auto annotations = detail::lookup(doc, page, "Annots");
  if (!annotations) {
    return annotations.error();
  }
  if (annotations.value().is_null()) {
    return {};
  }
  const auto* array = annotations.value().as_array();
  if (!array) {
    return Error{ErrorCode::SyntaxError, 0, "Expected /Annots array"};
  }
  if (array->elements.size() > doc.limits().max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many page annotations"};
  }
  CosArray copies;
  std::map<CosRef, CosRef> refs;
  for (const auto& item : array->elements) {
    auto ref = detail::allocate(doc, {});
    if (!ref) {
      return ref.error();
    }
    copies.elements.emplace_back(ref.value());
    if (auto original = item.as_ref()) {
      refs.emplace(*original, ref.value());
    }
  }
  for (std::size_t i = 0; i < array->elements.size(); ++i) {
    auto value = doc.dereference(array->elements[i]);
    if (!value) {
      return value.error();
    }
    if (!value.value().is_dict()) {
      return Error{ErrorCode::SyntaxError, 0, "Expected annotation dictionary"};
    }
    auto annot = *value.value().as_dict();
    annot.set("P", CosObject(owner));
    for (const auto key : {"Popup", "Parent", "IRT"}) {
      if (auto* link = annot.get_mut(key); link && link->is_ref()) {
        if (auto it = refs.find(*link->as_ref()); it != refs.end()) {
          *link = CosObject(it->second);
        }
      }
    }
    auto status =
        doc.replace_object(*copies.elements[i].as_ref(), CosObject::make_dict(std::move(annot)));
    if (!status) {
      return status.error();
    }
  }
  page.set("Annots", CosObject::make_array(std::move(copies)));
  return {};
}

Result<std::vector<std::byte>> decode_contents(const Document& doc, const CosObject& contents) {
  if (const auto* stream = contents.as_stream()) {
    return doc.decode_stream(*stream);
  }
  std::vector<std::byte> bytes;
  if (contents.is_null()) {
    return bytes;
  }
  const auto* array = contents.as_array();
  if (!array) {
    return Error{ErrorCode::SyntaxError, 0, "Expected /Contents stream or array"};
  }
  if (array->elements.size() > doc.limits().max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many page content streams"};
  }
  const auto limit = doc.limits().max_decompressed_bytes;
  for (std::size_t i = 0; i < array->elements.size(); ++i) {
    auto item = doc.dereference(array->elements[i]);
    if (!item) {
      return item.error();
    }
    const auto* stream = item.value().as_stream();
    if (!stream) {
      return Error{ErrorCode::SyntaxError, 0, "Expected stream in /Contents array"};
    }
    auto decoded = doc.decode_stream(*stream);
    if (!decoded) {
      return decoded.error();
    }
    const auto remaining = limit - bytes.size();
    const std::size_t separator = i == 0 ? 0 : 1;
    if (remaining < separator || decoded.value().size() > remaining - separator) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "Page contents exceed byte limit"};
    }
    if (i == 0) {
      bytes = std::move(decoded.value());
    } else {
      bytes.push_back(std::byte{'\n'});
      bytes.insert(bytes.end(), decoded.value().begin(), decoded.value().end());
    }
  }
  return bytes;
}

}  // namespace

Result<std::vector<ResolvedPage>> resolve_pages(const Document& doc) {
  return collect_pages(doc, nullptr);
}

Result<ResolvedPage> resolve_page(const Document& doc, std::size_t page_index) {
  return page_at(doc, page_index, true);
}

Result<std::vector<std::byte>> page_content_bytes(const Document& doc, const CosDict& page) {
  auto contents = detail::lookup(doc, page, "Contents");
  if (!contents) {
    return contents.error();
  }
  return decode_contents(doc, contents.value());
}

CosObject detail::box_object(PageBox box) {
  return CosObject::make_array({{CosObject::make_real(box.x0), CosObject::make_real(box.y0),
                                 CosObject::make_real(box.x1), CosObject::make_real(box.y1)}});
}

Result<std::vector<std::size_t>> parse_page_range(std::string_view spec, std::size_t page_count) {
  const bool odd = spec.ends_with(":odd");
  const bool even = spec.ends_with(":even");
  if (odd || even) {
    spec.remove_suffix(odd ? 4 : 5);
  }
  std::vector<std::size_t> pages;
  // Each run of x-prefixed exclusions belongs to the immediately preceding
  // range. Remove them before applying :odd/:even to the combined sequence.
  using Range = std::pair<std::size_t, std::size_t>;
  std::size_t offset = 0;
  auto read_range = [&]() -> Result<Range> {
    const auto comma = spec.find(',', offset);
    const auto term = spec.substr(offset, comma - offset);
    const auto dash = term.find('-');
    const auto first = endpoint(term.substr(0, dash), page_count, offset);
    if (!first) {
      return first.error();
    }
    const auto last =
        dash == term.npos ? first : endpoint(term.substr(dash + 1), page_count, offset + dash + 1);
    if (!last) {
      return last.error();
    }
    offset = comma == spec.npos ? spec.npos : comma + 1;
    return Range{first.value(), last.value()};
  };

  bool include = !even;
  auto remaining = SecurityLimits{}.max_object_count;
  std::vector<Range> excluded;
  while (offset != spec.npos) {
    const auto start = offset;
    auto group = read_range();
    if (!group) {
      return group.error();
    }
    const auto [first, last] = group.value();
    // Bound the work even for exclusions that discard an entire large range.
    const auto length = std::max(first, last) - std::min(first, last) + 1;
    const auto selected = odd || even ? length / 2 + (include ? length % 2 : 0) : length;
    if (selected > remaining) {
      return Error{ErrorCode::ContainerLimitExceeded, start, "Page range too large"};
    }
    remaining -= selected;

    excluded.clear();
    while (offset < spec.size() && spec[offset] == 'x') {
      ++offset;
      auto skip = read_range();
      if (!skip) {
        return skip.error();
      }
      const auto [a, b] = skip.value();
      excluded.emplace_back(std::min(a, b), std::max(a, b));
    }
    // Visit intervals in page traversal order, including for reverse ranges.
    const bool forward = first <= last;
    std::ranges::sort(excluded, [forward](Range a, Range b) {
      return forward ? a.first < b.first : a.second > b.second;
    });
    auto skip = excluded.begin();
    for (auto page = first;;) {
      while (skip != excluded.end() && (forward ? skip->second < page : skip->first > page)) {
        ++skip;
      }
      if (skip == excluded.end() || page < skip->first || page > skip->second) {
        if (include) {
          pages.push_back(page);
        }
        if (odd || even) {
          include = !include;
        }
      }
      if (page == last) {
        break;
      }
      page = forward ? page + 1 : page - 1;
    }
  }
  if (pages.empty()) {
    return Error{ErrorCode::SyntaxError, 0, "Empty page selection"};
  }
  return pages;
}

Result<std::size_t> page_count(const Document& doc) {
  return walk_pages(doc, [](const PageInfo&, const CosDict&, const CosDict&) {});
}

Result<std::vector<PageInfo>> list_pages(const Document& doc) {
  std::vector<PageInfo> pages;
  auto count = walk_pages(
      doc, [&](PageInfo info, const CosDict&, const CosDict&) { pages.push_back(info); });
  if (!count) {
    return count.error();
  }
  return pages;
}

Result<std::vector<CosRef>> page_content_refs(const Document& doc, CosRef page) {
  auto value = doc.resolve_object(page);
  if (!value) {
    return value.error();
  }
  const auto* dict = value.value().as_dict();
  if (!dict) {
    return Error{ErrorCode::SyntaxError, 0, "Expected a page dictionary"};
  }
  std::vector<CosRef> refs;
  const auto* contents = dict->get("Contents");
  if (!contents) {
    return refs;
  }
  auto resolved = doc.dereference(*contents);
  if (!resolved) {
    return resolved.error();
  }
  if (const auto* array = resolved.value().as_array()) {
    if (array->elements.size() > doc.limits().max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many page content streams"};
    }
    for (const auto& entry : array->elements) {
      if (const auto ref = entry.as_ref()) {
        refs.push_back(*ref);
      }
    }
  } else if (const auto ref = contents->as_ref()) {
    refs.push_back(*ref);
  }
  return refs;
}

Result<void> push_inherited_attributes_to_pages(Document& doc) {
  Edits parents;
  auto pages = collect_pages(doc, &parents);
  if (!pages) {
    return pages.error();
  }
  for (auto& page : pages.value()) {
    auto result = doc.replace_object(page.info.ref, CosObject::make_dict(std::move(page.dict)));
    if (!result) {
      return result.error();
    }
  }
  for (auto& [ref, dict] : parents) {
    for (const auto key : inherited_keys) {
      detail::erase(dict, key);
    }
    auto result = doc.replace_object(ref, CosObject::make_dict(std::move(dict)));
    if (!result) {
      return result.error();
    }
  }
  return {};
}

Result<void> rotate_page(Document& doc, std::size_t page_index, int angle, bool relative) {
  if (angle % 90 != 0) {
    return Error{ErrorCode::SyntaxError, 0, "Rotation must be a multiple of 90 degrees"};
  }
  auto page = page_at(doc, page_index);
  if (!page) {
    return page.error();
  }
  auto& [info, dict] = page.value();
  const int rotation = normalize(angle % 360 + (relative ? info.rotate : 0));
  dict.set("Rotate", CosObject::make_int(rotation));
  return doc.replace_object(info.ref, CosObject::make_dict(std::move(dict)));
}

Result<void> set_page_box(Document& doc, std::size_t page_index, std::string_view box_name,
                          PageBox box) {
  if (box_name.starts_with('/')) {
    box_name.remove_prefix(1);
  }
  if (box_name != "MediaBox" && box_name != "CropBox" && box_name != "TrimBox" &&
      box_name != "BleedBox" && box_name != "ArtBox") {
    return Error{ErrorCode::SyntaxError, 0, "Unknown page box"};
  }
  if (auto status = validate_box(box); !status) {
    return status;
  }
  auto page = page_at(doc, page_index);
  if (!page) {
    return page.error();
  }
  auto& [info, dict] = page.value();
  dict.set(std::string(box_name), detail::box_object(box));
  return doc.replace_object(info.ref, CosObject::make_dict(std::move(dict)));
}

Result<void> coalesce_page_contents(Document& doc, std::size_t page_index) {
  auto page = page_at(doc, page_index);
  if (!page) {
    return page.error();
  }
  auto& [info, dict] = page.value();
  auto contents = detail::lookup(doc, dict, "Contents");
  if (!contents) {
    return contents.error();
  }
  if (contents.value().is_null() || contents.value().is_stream()) {
    return {};
  }
  auto bytes = decode_contents(doc, contents.value());
  if (!bytes) {
    return bytes.error();
  }
  auto ref = detail::store_stream(doc, {}, std::move(bytes.value()));
  if (!ref) {
    return ref.error();
  }
  dict.set("Contents", CosObject(ref.value()));
  return doc.replace_object(info.ref, CosObject::make_dict(std::move(dict)));
}

Result<CosRef> insert_blank_page(Document& doc, std::size_t insert_at, PageBox media_box) {
  if (auto status = validate_box(media_box); !status) {
    return status.error();
  }
  std::vector<CosRef> order;
  if (doc.trailer().contains("Root")) {
    auto count = walk_pages(
        doc, [&](PageInfo info, const CosDict&, const CosDict&) { order.push_back(info.ref); });
    if (!count) {
      return count.error();
    }
  }
  if (insert_at > order.size()) {
    return Error{ErrorCode::NotFound, 0, "Page index out of range"};
  }

  // A blank page needs no /Contents. Rebuilding resolves inherited attributes
  // on the old leaves only, leaving the new sheet unrotated and uncropped.
  CosDict page;
  page.set("Type", CosObject::make_name("Page"));
  page.set("MediaBox", detail::box_object(media_box));
  page.set("Resources", CosObject::make_dict({}));
  auto draft = doc;
  auto ref = detail::allocate(draft, CosObject::make_dict(std::move(page)));
  if (!ref) {
    return ref.error();
  }
  order.insert(order.begin() + static_cast<std::ptrdiff_t>(insert_at), ref.value());
  if (auto status = rebuild_page_tree(draft, order); !status) {
    return status.error();
  }
  doc = std::move(draft);
  return ref;
}

Result<void> rebuild_page_tree(Document& doc, const std::vector<CosRef>& ordered_pages) {
  if (ordered_pages.size() > doc.limits().max_object_count ||
      !std::in_range<std::int64_t>(ordered_pages.size())) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many pages"};
  }

  // Resolve inheritance before detaching any original parent. New documents
  // (including assembly outputs) can start with just the page objects.
  CosDict catalog;
  std::map<CosRef, ResolvedPage> original;
  if (doc.trailer().contains("Root")) {
    auto existing = detail::catalog(doc);
    if (!existing) {
      return existing.error();
    }
    catalog = std::move(existing.value());
    if (catalog.contains("Pages")) {
      auto pages = resolve_pages(doc);
      if (!pages) {
        return pages.error();
      }
      for (auto& page : pages.value()) {
        original.emplace(page.info.ref, std::move(page));
      }
    }
  } else {
    catalog.set("Type", CosObject::make_name("Catalog"));
  }

  struct Node {
    CosRef ref;
    CosDict dict;
    std::size_t count;
  };
  std::vector<Node> nodes;
  std::vector<std::optional<std::size_t>> indices;
  const auto* labels = catalog.get("PageLabels");
  std::set<CosRef> used;
  for (auto ref : ordered_pages) {
    const auto it = original.find(ref);
    if (labels) {
      indices.push_back(it == original.end() ? std::nullopt : std::optional{it->second.info.index});
    }
    CosDict dict;
    if (it != original.end()) {
      dict = it->second.dict;
    } else {
      auto obj = doc.resolve_object(ref);
      if (!obj) {
        return obj.error();
      }
      const auto* page = obj.value().as_dict();
      if (!page || page->get_name("Type") != "Page") {
        return Error{ErrorCode::SyntaxError, 0, "Expected /Page in ordered pages"};
      }
      dict = *page;
    }
    if (!used.insert(ref).second) {
      auto duplicate = detail::allocate(doc, {});
      if (!duplicate) {
        return duplicate.error();
      }
      ref = duplicate.value();
      auto status = duplicate_annotations(doc, dict, ref);
      if (!status) {
        return status.error();
      }
    }
    nodes.push_back({ref, std::move(dict), 1});
  }
  if (labels) {
    auto remapped = detail::remap_page_labels(doc, *labels, indices);
    if (!remapped) {
      return remapped.error();
    }
    if (remapped.value().is_null()) {
      detail::erase(catalog, "PageLabels");
    } else {
      catalog.set("PageLabels", std::move(remapped.value()));
    }
  }

  // Build one level at a time. Distribute children evenly (including empty
  // and singleton trees), and keep edits staged until every parent exists.
  const auto fanout = std::min<std::size_t>(32, doc.limits().max_container_elements);
  if (fanout < 2) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Page tree fanout limit too small"};
  }
  std::size_t start = 0;
  std::size_t depth = 0;
  do {
    const auto end = nodes.size();
    const auto width = end - start;
    if (width > 0 && ++depth > doc.limits().max_nesting_depth) {
      return Error{ErrorCode::NestingDepthExceeded, 0, "Page tree depth exceeded"};
    }
    const auto groups = width == 0 ? 1 : (width - 1) / fanout + 1;
    for (std::size_t group = 0; group < groups; ++group) {
      auto parent = detail::allocate(doc, {});
      if (!parent) {
        return parent.error();
      }
      const auto size = width / groups + (group < width % groups ? 1U : 0U);
      std::size_t count = 0;
      CosArray kids;
      for (std::size_t i = 0; i < size; ++i) {
        auto& child = nodes[start++];
        child.dict.set("Parent", CosObject(parent.value()));
        kids.elements.emplace_back(child.ref);
        count += child.count;
      }
      CosDict dict;
      dict.set("Type", CosObject::make_name("Pages"));
      dict.set("Count", CosObject::make_int(static_cast<std::int64_t>(count)));
      dict.set("Kids", CosObject::make_array(std::move(kids)));
      nodes.push_back({parent.value(), std::move(dict), count});
    }
  } while (nodes.size() - start > 1);

  catalog.set("Pages", CosObject(nodes.back().ref));
  auto result = detail::replace_catalog(doc, std::move(catalog));
  if (!result) {
    return result.error();
  }
  for (auto& node : nodes) {
    auto replaced = doc.replace_object(node.ref, CosObject::make_dict(std::move(node.dict)));
    if (!replaced) {
      return replaced.error();
    }
  }
  return {};
}

}  // namespace vellum::doc
