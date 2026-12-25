#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <utility>
#include <vector>

#include "vellum/doc/document.hpp"

namespace vellum::doc::detail {

inline Result<double> font_number(const Document& doc, const cos::CosObject& item) {
  auto obj = doc.dereference(item);
  if (!obj) {
    return obj.error();
  }
  const auto value = obj.value().as_number();
  if (!value || !std::isfinite(*value)) {
    return Error{ErrorCode::SyntaxError, 0, "Expected a finite number in font array"};
  }
  return *value;
}

// Share validation and normalization between extraction and FreeText reflow.
// A range stores (first CID, last CID, advance, two-coordinate origin).
template <typename Range>
Result<void> read_cid_widths(const Document& doc, const cos::CosObject& object, bool vertical,
                             std::vector<Range>& ranges) {
  using cos::CosObject;
  const auto* list = object.as_array();
  if (!list) {
    return Error{ErrorCode::SyntaxError, 0, "Expected a CIDFont width array"};
  }
  std::span<const CosObject> entries(list->elements);
  const std::size_t stride = vertical ? 3 : 1;
  auto remaining = doc.limits().max_container_elements;
  if (entries.size() > remaining) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many CIDFont width operands"};
  }

  // For /W2 each entry is (w1y, v1x, v1y). Store constant ranges compactly.
  const auto append = [&](std::uint32_t first, std::uint32_t last,
                          std::span<const CosObject> values) -> Result<void> {
    if (!remaining) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many CIDFont widths"};
    }
    --remaining;
    std::array<double, 3> triple{};
    for (std::size_t i = 0; i < stride; ++i) {
      auto value = font_number(doc, values[i]);
      if (!value) {
        return value.error();
      }
      triple[i] = value.value() / 1000;
    }
    ranges.push_back({first, last, triple[0], {triple[1], triple[2]}});
    return {};
  };

  while (!entries.empty()) {
    if (entries.size() < 2) {
      return Error{ErrorCode::SyntaxError, 0, "Truncated CIDFont width range"};
    }
    auto start = doc.dereference(entries[0]);
    auto next = doc.dereference(entries[1]);
    if (!start || !next) {
      return !start ? start.error() : next.error();
    }
    const auto first = start.value().as_int();
    if (!first || !std::in_range<std::uint16_t>(*first)) {
      return Error{ErrorCode::SyntaxError, 0, "Invalid CIDFont start CID"};
    }
    auto cid = static_cast<std::uint32_t>(*first);
    entries = entries.subspan(2);
    if (const auto* array = next.value().as_array()) {
      std::span<const CosObject> values(array->elements);
      if (values.empty() || values.size() % stride != 0 || values.size() / stride > 65536U - cid) {
        return Error{ErrorCode::SyntaxError, 0, "Invalid CIDFont width list"};
      }
      while (!values.empty()) {
        if (auto status = append(cid, cid, values.first(stride)); !status) {
          return status;
        }
        values = values.subspan(stride);
        ++cid;
      }
    } else {
      const auto last = next.value().as_int();
      if (!last || *last < *first || *last > 65535 || entries.size() < stride) {
        return Error{ErrorCode::SyntaxError, 0, "Invalid CIDFont end CID or width"};
      }
      if (auto status = append(cid, static_cast<std::uint32_t>(*last), entries.first(stride));
          !status) {
        return status;
      }
      entries = entries.subspan(stride);
    }
  }

  std::ranges::sort(ranges, {}, &Range::first);
  for (std::size_t i = 1; i < ranges.size(); ++i) {
    if (ranges[i].first <= ranges[i - 1].last) {
      return Error{ErrorCode::SyntaxError, 0, "Overlapping CIDFont width ranges"};
    }
  }
  return {};
}

}  // namespace vellum::doc::detail
