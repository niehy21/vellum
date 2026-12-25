#include "page_labels.hpp"

#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <utility>

#include "doc_util.hpp"

namespace vellum::doc::detail {
namespace {
using cos::CosDict;
using cos::CosObject;

struct Label {
  CosObject style;
  CosObject prefix;
  std::int64_t start = 1;

  // Each reference to a shared string stores another copy. Reordering can
  // also turn a single numbered range into a separate range for every page.
  Result<void> charge(std::size_t& remaining) const {
    const auto name = style.is_name() ? style.as_name()->value.size() : 0;
    const auto text = prefix.is_string() ? prefix.as_string()->bytes.size() : 0;
    if (name > remaining || text > remaining - name) {
      return Error{ErrorCode::StringLimitExceeded, 0, "Page labels exceed string byte limit"};
    }
    remaining -= name + text;
    return {};
  }
};

class LabelTree {
public:
  explicit LabelTree(const Document& src)
      : src_(src), remaining_bytes_(src.limits().max_string_bytes) {}

  Result<void> read(const CosObject& node, std::size_t depth = 0) {
    if (depth >= src_.limits().max_nesting_depth) {
      return Error{ErrorCode::NestingDepthExceeded, 0, "Page label tree too deep"};
    }
    if (auto ref = node.as_ref(); ref && !visited_.insert(*ref).second) {
      return Error{ErrorCode::CycleDetected, 0, "Cycle in /PageLabels"};
    }
    if (nodes_ >= src_.limits().max_object_count) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many page label nodes"};
    }
    ++nodes_;
    auto object = src_.dereference(node);
    if (!object) {
      return object.error();
    }
    const auto* dict = object.value().as_dict();
    if (!dict) {
      return Error{ErrorCode::SyntaxError, 0, "Expected page label node"};
    }
    if (dict->entries.size() > src_.limits().max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Page label node exceeds entry limit"};
    }
    const bool branch = dict->contains("Kids");
    if (branch && dict->contains("Nums")) {
      return Error{ErrorCode::SyntaxError, 0, "Page label node has both /Kids and /Nums"};
    }
    auto items = lookup(src_, *dict, branch ? "Kids" : "Nums");
    if (!items) {
      return items.error();
    }
    const auto* array = items.value().as_array();
    if (!array || (!branch && array->elements.size() % 2 != 0)) {
      return Error{ErrorCode::SyntaxError, 0, "Invalid page label number tree"};
    }
    if (array->elements.size() > src_.limits().max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Page label array exceeds entry limit"};
    }
    for (std::size_t i = 0; i < array->elements.size(); i += branch ? 1 : 2) {
      const auto& key = array->elements[i];
      auto status = branch ? read(key, depth + 1) : add(key, array->elements[i + 1]);
      if (!status) {
        return status.error();
      }
    }
    return {};
  }

  std::map<std::size_t, Label> ranges;

private:
  Result<void> add(const CosObject& key, const CosObject& value) {
    auto number = src_.dereference(key);
    if (!number) {
      return number.error();
    }
    auto index = number.value().as_int();
    if (!index || !std::in_range<std::size_t>(*index)) {
      return Error{ErrorCode::SyntaxError, 0, "Invalid /PageLabels key"};
    }
    const auto page = static_cast<std::size_t>(*index);
    if (page >= src_.limits().max_object_count) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Page label index exceeds object limit"};
    }
    if (ranges.contains(page)) {
      return Error{ErrorCode::SyntaxError, 0, "Duplicate /PageLabels key"};
    }
    auto object = src_.dereference(value);
    if (!object) {
      return object.error();
    }
    const auto* dict = object.value().as_dict();
    if (!dict) {
      return Error{ErrorCode::SyntaxError, 0, "Invalid /PageLabels range"};
    }
    if (dict->entries.size() > src_.limits().max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Page label range exceeds entry limit"};
    }
    auto style = lookup(src_, *dict, "S");
    auto prefix = lookup(src_, *dict, "P");
    auto start = lookup(src_, *dict, "St");
    if (!style || !prefix || !start) {
      return !style ? style.error() : !prefix ? prefix.error() : start.error();
    }
    if ((!style.value().is_null() && !style.value().is_name()) ||
        (!prefix.value().is_null() && !prefix.value().is_string()) ||
        (!start.value().is_null() && start.value().as_int().value_or(0) < 1)) {
      return Error{ErrorCode::SyntaxError, 0, "Invalid page label style, prefix or start"};
    }
    Label label{std::move(style.value()), std::move(prefix.value()),
                start.value().as_int().value_or(1)};
    auto status = label.charge(remaining_bytes_);
    if (!status) {
      return status.error();
    }
    ranges.emplace(page, std::move(label));
    return {};
  }

  const Document& src_;
  std::size_t remaining_bytes_;
  std::set<cos::CosRef> visited_;
  std::size_t nodes_ = 0;
};

}  // namespace

Result<CosObject> remap_page_labels(const Document& src, const CosObject& tree,
                                    std::span<const std::optional<std::size_t>> indices) {
  if (indices.size() > src.limits().max_object_count ||
      !std::in_range<std::int64_t>(indices.size())) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many output pages for page labels"};
  }
  LabelTree labels(src);
  auto status = labels.read(tree);
  if (!status) {
    return status.error();
  }
  cos::CosArray nums;
  const Label decimal{CosObject::make_name("D"), {}, 1};
  const Label* previous = nullptr;
  std::size_t last = 0;
  auto remaining_bytes = src.limits().max_string_bytes;
  for (std::size_t i = 0; i < indices.size(); ++i) {
    const Label* label = &decimal;
    auto offset = i;
    if (indices[i]) {
      auto range = labels.ranges.upper_bound(*indices[i]);
      if (range != labels.ranges.begin()) {
        --range;
        label = &range->second;
        offset = *indices[i] - range->first;
      }
    }
    // Keep contiguous runs compact, but restart numbering after a gap,
    // reversal or duplicate. Prefix-only ranges have no counter to restart.
    if (previous != label || (!label->style.is_null() && offset != last + 1)) {
      if (src.limits().max_container_elements - nums.elements.size() < 2 ||
          (!label->style.is_null() &&
           std::cmp_greater(offset, std::numeric_limits<std::int64_t>::max() - label->start))) {
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Remapped page labels exceed limit"};
      }
      status = label->charge(remaining_bytes);
      if (!status) {
        return status.error();
      }
      CosDict entry;
      if (!label->style.is_null()) {
        entry.set("S", label->style);
        const auto start = label->start + static_cast<std::int64_t>(offset);
        if (start != 1) {
          entry.set("St", CosObject::make_int(start));
        }
      }
      if (!label->prefix.is_null()) {
        entry.set("P", label->prefix);
      }
      if (entry.entries.size() > src.limits().max_container_elements) {
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Remapped label exceeds entry limit"};
      }
      nums.elements.push_back(CosObject::make_int(static_cast<std::int64_t>(i)));
      nums.elements.push_back(CosObject::make_dict(std::move(entry)));
    }
    previous = label;
    last = offset;
  }
  if (nums.elements.empty()) {
    return CosObject{};
  }
  CosDict result;
  result.set("Nums", CosObject::make_array(std::move(nums)));
  return CosObject::make_dict(std::move(result));
}

}  // namespace vellum::doc::detail
